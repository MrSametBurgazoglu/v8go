// Copyright 2019 Roger Chapman and the v8go contributors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "v8go.h"

#include <stdio.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <condition_variable>
#include <mutex>
#include <limits>
#include <mutex>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "_cgo_export.h"
#include "v8-extension.h"
#include "v8-inspector.h"

// V8 finishes optimised code on threads of its own and asks the isolate's
// thread to take it over through the stack guard. This is the part of that
// class the archive exports; see CodeWaiting. It is not public API: compare the
// flags with V8's src/execution/stack-guard.h at every V8 upgrade (README).
namespace v8 {
namespace internal {
class StackGuard final {
 public:
  enum InterruptFlag : uint32_t {
    INSTALL_CODE = 1 << 2,
    INSTALL_BASELINE_CODE = 1 << 3,
    INSTALL_MAGLEV_CODE = 1 << 9,
  };
  bool CheckInterrupt(InterruptFlag flag);
  void RequestInterrupt(InterruptFlag flag);
};
}  // namespace internal
}  // namespace v8

using namespace v8;

auto default_platform = platform::NewDefaultPlatform();
ArrayBuffer::Allocator* default_allocator;

// BoundedArrayBufferAllocator refuses a request past a ceiling instead of
// letting V8's default allocator take the process down.
//
// V8's default allocator calls FatalProcessOutOfMemory when the underlying
// allocation fails, which is an abort: SIGTRAP, no Go panic, nothing above can
// catch it, and the embedder's whole process goes. That is the right behaviour
// for a shell whose only job is to run one script, and the wrong one for a
// browser, where the allocation size is chosen by the PAGE:
//
//     new Int32Array(536870911)   // two gigabytes
//
// is four lines of script that end the browser. Returning nullptr instead is
// what the ArrayBuffer::Allocator contract asks for on failure, and V8 turns it
// into the RangeError every engine throws: "Array buffer allocation failed".
//
// The ceiling is deliberately generous — a page doing real work with typed
// arrays (a decoder, a wasm heap, an image buffer) stays well under it — and
// the point is not the number but that a limit exists at all and that passing
// it is an exception rather than an abort. Allocate() still tries the real
// allocation below the ceiling and still returns nullptr if THAT fails, so a
// machine genuinely out of memory also throws rather than aborting.
//
// The memory itself comes from V8's default allocator. With the V8 sandbox on,
// every ArrayBuffer backing store has to lie inside the sandbox's reserved
// region, and only V8's own allocator knows where that is: calloc'd memory is
// refused (a sandboxed V8 CHECKs that a backing store is inside it). Without
// the sandbox the default allocator is malloc and calloc, so the delegation
// costs nothing there.
class BoundedArrayBufferAllocator : public ArrayBuffer::Allocator {
 public:
  explicit BoundedArrayBufferAllocator(size_t ceiling)
      : ceiling_(ceiling), inner_(ArrayBuffer::Allocator::NewDefaultAllocator()) {
    size_t inner_max = inner_->MaxAllocationSize();
    if (inner_max < ceiling_) {
      ceiling_ = inner_max;
    }
  }

  void* Allocate(size_t length) override {
    if (length > ceiling_) {
      return nullptr;
    }
    return inner_->Allocate(length);
  }

  void* AllocateUninitialized(size_t length) override {
    if (length > ceiling_) {
      return nullptr;
    }
    return inner_->AllocateUninitialized(length);
  }

  void Free(void* data, size_t length) override { inner_->Free(data, length); }

  // Said up front, so V8 throws its RangeError for a length past the ceiling
  // without trying: a refused Allocate() first makes V8 collect garbage to
  // make room, three times over, and that pressure reached the embedder's
  // near-heap-limit callback -- which ends the page for asking.
  size_t MaxAllocationSize() const override { return ceiling_; }

  // The sandbox's page allocator when it is on, which is what V8 expects of
  // an allocator whose memory is inside the sandbox.
  PageAllocator* GetPageAllocator() override { return inner_->GetPageAllocator(); }

 private:
  size_t ceiling_;
  std::unique_ptr<ArrayBuffer::Allocator> inner_;
};

// One gibibyte. Chromium's own limit for a single ArrayBuffer on 64-bit is of
// this order, and a page that needs more than a gigabyte in one buffer is not a
// page a browser can serve anyway.
static const size_t kMaxArrayBufferBytes = 1024ull * 1024ull * 1024ull;

const int ScriptCompilerNoCompileOptions = ScriptCompiler::kNoCompileOptions;
const int ScriptCompilerConsumeCodeCache = ScriptCompiler::kConsumeCodeCache;
const int ScriptCompilerEagerCompile = ScriptCompiler::kEagerCompile;

// ValueList is the values tracked against a context, so that closing it can
// free those still outstanding: an intrusive list through the values
// themselves. It was a std::unordered_map keyed by id, which nothing looked a
// value up in -- tracking only inserted, erased and iterated -- and which cost
// a hash, a node allocation and its free per value, every value a binding
// minted. On a YouTube watch page scrolled while it played, ValueRelease was
// 8% of the loop thread.
struct ValueList {
  m_value* head = nullptr;
  int count = 0;
  int size() const { return count; }
  inline void add(m_value* val);
  inline void remove(m_value* val);
  struct iterator {
    m_value* at;
    m_value* operator*() const { return at; }
    inline iterator& operator++();
    bool operator!=(const iterator& o) const { return at != o.at; }
  };
  iterator begin() const { return iterator{head}; }
  iterator end() const { return iterator{nullptr}; }
};

struct m_ctx {
  Isolate* iso;
  ValueList vals;
  std::vector<m_unboundScript*> unboundScripts;
  // In-memory registry of ES module source keyed by the specifier string that
  // JS passes to import(). Consulted by the dynamic-import host hook.
  std::unordered_map<std::string, std::string> modules;
  // The module map the spec requires: one compiled record per specifier, so a
  // specifier is instantiated and evaluated exactly once however many times it
  // is imported. Without it every import() compiled a fresh record and
  // re-evaluated the module — and a module that imports itself (webpack and
  // rspack bundles do, to reach their own runtime) re-entered without bound
  // until the heap was gone.
  std::unordered_map<std::string, Global<Module>> moduleRecords;
  // The parse error of a registry module that did not compile, kept as the
  // module map keeps a module script's error to rethrow: every import() of
  // it rejects with the same SyntaxError object (HTML's "module script with
  // a parse error"; html/semantics/scripting-1/the-script-element/module/
  // dynamic-import/dynamic-imports-script-error.html).
  std::unordered_map<std::string, Global<Value>> moduleCompileErrors;
  // The import() calls the embedder is still loading, by the ticket its
  // resolver answered with (ContextResumeDynamicImport).
  std::unordered_map<long long, Global<Promise::Resolver>> pendingImports;
  Persistent<Context> ptr;
  // nextValId numbers the values tracked here; 0 means untracked, so the
  // first id must be 1. It was left uninitialised: a context whose struct
  // landed on memory holding -1 gave its first value id 0, which
  // ValueRelease then freed without unlinking it, and ContextFree reset the
  // freed handle (V8 "Check failed: node->IsInUse()").
  long nextValId = 0;
  // use_depth counts the C frames on the stack that are working in this
  // context: an entry (LOCAL_CONTEXT, LOCAL_VALUE and the explicit scopes that
  // take a ContextPtr) or a Go callback dispatched for a function or
  // interceptor the context owns. See ContextInUse.
  int use_depth = 0;
  // collected_tokens are the token-weak handles the collection now running
  // has freed, on the isolate's internal context only: they go to the
  // embedder in one call as it ends (deliverCollectedTokens).
  std::vector<int64_t> collected_tokens;
  // freed is set when ContextFree ran while the context was in use: the
  // struct is then deleted by the last ContextUse to leave, not by the free.
  bool freed = false;
  // lastException is the value behind the most recent RtnError the isolate
  // produced, on the isolate's internal context only (ContextTakeException).
  // Weak: an error nobody asks for must not keep its realm alive.
  Global<Value> lastException;
  // importMetaInit is called with (import.meta, url) the first time a module
  // in this context touches import.meta, after `url` is set: the embedder's
  // hook for the rest of the object (HTML's import.meta.resolve).
  // ContextSetImportMetaInitializer.
  Global<Function> importMetaInit;
  // collected is set when V8 has collected a context made weak by
  // ContextSetWeak; weak_token is what its collection reported.
  bool collected = false;
  int64_t weak_token = 0;
  // recent is, on an isolate's internal context only, the contexts lately
  // called back in by their reference (contextOf). Read and written under the
  // isolate's lock.
  static const int kRecent = 64;
  struct {
    int ref = 0;
    m_ctx* ctx = nullptr;
  } recent[kRecent];
  // filed is where the isolate's internal context keeps this one in recent.
  m_ctx** filed = nullptr;
};

static void contextDelete(m_ctx* ctx);

// ContextUse marks a context in use for the life of one C frame. ContextFree
// deletes the m_ctx and every m_value tracked in it, so an embedder that frees
// a context while one of these is live has pulled the struct out from under a
// caller that will still write through it; ContextInUse is how it asks first.
namespace {
void xoFailedAccessCheck(Local<Object> target, AccessType type, Local<Value>);
}  // namespace

struct ContextUse {
  explicit ContextUse(m_ctx* ctx) : ctx_(ctx) {
    if (ctx_ != nullptr) {
      ctx_->use_depth++;
      // The failed-access-check callback lives in V8's per-thread state,
      // which a Locker on another thread starts without: set where every
      // entry into a context passes, so the thread that runs the script has
      // it. See xoFailedAccessCheck; with no hook it throws V8's own
      // TypeError, so an isolate that never asked for one sees no change.
      ctx_->iso->SetFailedAccessCheckCallbackFunction(xoFailedAccessCheck);
    }
  }
  ~ContextUse() {
    if (ctx_ != nullptr && --ctx_->use_depth == 0 && ctx_->freed) {
      contextDelete(ctx_);
    }
  }
  ContextUse(const ContextUse&) = delete;
  ContextUse& operator=(const ContextUse&) = delete;

 private:
  m_ctx* ctx_;
};

// ValueHandle is what an m_value holds: a Global, or -- for a callback's
// receiver and arguments while the call runs -- the Local V8 made the call
// with. Most bindings read an argument and are done with it, and a Global made
// and destroyed for each was a node taken from V8's handle storage and given
// back for every value of every call. The Local lives in the frame of the
// C++ callback that made the call, which outlives every use inside it; one
// still held when that frame ends is made a Global then (CallValues), and one
// made weak is made a Global first, so nothing outside this file can tell.
class ValueHandle {
 public:
  Local<Value> Get(Isolate* iso) const {
    return local_.IsEmpty() ? global_.Get(iso) : local_;
  }
  bool IsEmpty() const { return local_.IsEmpty() && global_.IsEmpty(); }
  bool IsWeak() const { return local_.IsEmpty() && global_.IsWeak(); }
  void Reset() {
    local_.Clear();
    if (!global_.IsEmpty()) {
      global_.Reset();
    }
  }
  void Reset(Isolate* iso, const Global<Value>& other) {
    local_.Clear();
    global_.Reset(iso, other);
  }
  ValueHandle& operator=(Global<Value>&& other) {
    local_.Clear();
    global_ = std::move(other);
    return *this;
  }
  void Borrow(Isolate* iso, Local<Value> value) {
    iso_ = iso;
    local_ = value;
  }
  // Keep makes a borrowed value the handle's own.
  void Keep() {
    if (!local_.IsEmpty()) {
      global_.Reset(iso_, local_);
      local_.Clear();
    }
  }
  template <typename P>
  void SetWeak(P* parameter,
               typename WeakCallbackInfo<P>::Callback callback,
               WeakCallbackType type) {
    Keep();
    global_.SetWeak(parameter, callback, type);
  }
  template <typename P>
  P* ClearWeak() {
    return global_.template ClearWeak<P>();
  }
  void ClearWeak() {
    if (local_.IsEmpty()) {
      global_.ClearWeak();
    }
  }

 private:
  Global<Value> global_;
  Local<Value> local_;
  Isolate* iso_ = nullptr;
};

struct m_value {
  long id;
  Isolate* iso;
  m_ctx* ctx;
  ValueHandle ptr;
  // weak_token is what a token-weak handle reports when it is collected
  // (ValueSetWeakToken); zero otherwise.
  int64_t weak_token = 0;
  // weakened marks a handle ContextWeakenValues made weak, for
  // ContextStrengthenValues to take back.
  bool weakened = false;
  // prev and next link the value into its context's ValueList while it is
  // tracked (id != 0).
  m_value* prev = nullptr;
  m_value* next = nullptr;
  // home is the slot of the running callback that made this value for its
  // receiver or an argument (CallValues), emptied when the value is freed
  // before the call ends.
  m_value** home = nullptr;

  m_value() = default;
  ~m_value() {
    if (home != nullptr) {
      *home = nullptr;
    }
  }
  m_value(const m_value&) = delete;
  m_value& operator=(const m_value&) = delete;

  // Values are made and freed one or more a call, so their memory is kept
  // on a short list per thread rather than handed back to the allocator.
  static void* operator new(size_t size);
  static void operator delete(void* p);
};

namespace {
struct ValuePool {
  static const int kMax = 2048;
  void* free[kMax];
  int n = 0;
  // A thread's end runs destructors in no useful order against a value freed
  // later on it: closed sends those to the allocator.
  bool closed = false;
  ~ValuePool() {
    closed = true;
    while (n > 0) {
      ::operator delete(free[--n]);
    }
  }
};
thread_local ValuePool valuePool;
}  // namespace

void* m_value::operator new(size_t size) {
  ValuePool& pool = valuePool;
  if (pool.n > 0) {
    return pool.free[--pool.n];
  }
  return ::operator new(size);
}

void m_value::operator delete(void* p) {
  ValuePool& pool = valuePool;
  if (p != nullptr && !pool.closed && pool.n < ValuePool::kMax) {
    pool.free[pool.n++] = p;
    return;
  }
  ::operator delete(p);
}

inline void ValueList::add(m_value* val) {
  count++;
  val->prev = nullptr;
  val->next = head;
  if (head != nullptr) {
    head->prev = val;
  }
  head = val;
}

inline void ValueList::remove(m_value* val) {
  if (val->prev == nullptr && head != val) {
    return;  // not in this list
  }
  count--;
  if (val->prev != nullptr) {
    val->prev->next = val->next;
  } else if (head == val) {
    head = val->next;
  }
  if (val->next != nullptr) {
    val->next->prev = val->prev;
  }
  val->prev = val->next = nullptr;
}

inline ValueList::iterator& ValueList::iterator::operator++() {
  at = at->next;
  return *this;
}

// contextDelete deletes a context's struct, and any value tracked in it after
// ContextFree emptied it (a deferred free's callers may still mint some).
static void contextDelete(m_ctx* ctx) {
  for (m_value* value = ctx->vals.head; value != nullptr;) {
    m_value* next = value->next;
    value->ptr.Reset();
    delete value;
    value = next;
  }
  ctx->vals.head = nullptr;
  ctx->vals.count = 0;
  delete ctx;
}

struct m_template {
  Isolate* iso;
  // Heap-allocate the persistent so we can intentionally leak the handle in
  // TemplateFreeWrapper when the finalizer may outlive the isolate. V8 14.x
  // removed PersistentBase::Empty() (the old non-disposing clear), so the only
  // way to free the struct without triggering a V8 DCHECK on a dead isolate
  // is to drop the pointer to the persistent rather than destruct it. The
  // handle slot leaks but is reclaimed on Isolate::Dispose.
  Persistent<Template>* ptr;
};

struct m_unboundScript {
  Persistent<UnboundScript> ptr;
};

const char* CopyString(std::string str) {
  int len = str.length();
  char* mem = (char*)malloc(len + 1);
  memcpy(mem, str.data(), len);
  mem[len] = 0;
  return mem;
}

const char* CopyString(String::Utf8Value& value) {
  if (value.length() == 0) {
    return nullptr;
  }
  return CopyString(std::string(*value, value.length()));
}

static RtnError ExceptionError(TryCatch& try_catch,
                               Isolate* iso,
                               Local<Context> ctx) {
  HandleScope handle_scope(iso);

  RtnError rtn = {nullptr, nullptr, nullptr};

  if (try_catch.HasTerminated()) {
    rtn.msg =
        CopyString("ExecutionTerminated: script execution has been terminated");
    return rtn;
  }

  String::Utf8Value exception(iso, try_catch.Exception());
  rtn.msg = CopyString(exception);

  // The thrown value itself, for an embedder that reports it: an ErrorEvent's
  // `error` is the object the script threw, not its text.
  if (m_ctx* ictx = static_cast<m_ctx*>(iso->GetData(0))) {
    ictx->lastException.Reset(iso, try_catch.Exception());
    ictx->lastException.SetWeak();
  }

  Local<Message> msg = try_catch.Message();
  if (!msg.IsEmpty()) {
    rtn.opaque = msg->IsOpaque() ? 1 : 0;
    String::Utf8Value origin(iso, msg->GetScriptOrigin().ResourceName().As<Value>());
    std::ostringstream sb;
    sb << *origin;
    Maybe<int> line = try_catch.Message()->GetLineNumber(ctx);
    if (line.IsJust()) {
      sb << ":" << line.ToChecked();
    }
    Maybe<int> start = try_catch.Message()->GetStartColumn(ctx);
    if (start.IsJust()) {
      sb << ":"
         << start.ToChecked() + 1;  // + 1 to match output from stack trace
    }
    rtn.location = CopyString(sb.str());
  }

  Local<Value> mstack;
  if (try_catch.StackTrace(ctx).ToLocal(&mstack)) {
    String::Utf8Value stack(iso, mstack);
    rtn.stack = CopyString(stack);
  }

  return rtn;
}

m_value* tracked_value(m_ctx* ctx, m_value* val) {
  // (rogchap) we track values against a context so that when the context is
  // closed (either manually or GC'd by Go) we can also release all the
  // values associated with the context;
  if (val->id == 0) {
    val->id = ++ctx->nextValId;
    ctx->vals.add(val);
  }

  return val;
}

m_unboundScript* tracked_unbound_script(m_ctx* ctx, m_unboundScript* us) {
  ctx->unboundScripts.push_back(us);

  return us;
}

extern "C" {

/********** Isolate **********/

// CodeWaiting keeps V8's word that code is ready across a Locker.
//
// A background compile that finishes sets a flag in the isolate's stack guard,
// and the next script to run sees it, puts the code in use and frees what the
// compile held. A Locker that is a thread's outermost one clears every flag
// first (ThreadManager::RestoreThread, StackGuard::InitThread). An embedder
// that holds the lock throughout never notices; here it is taken for each call
// from Go, so a compile that finished between two calls was forgotten: its
// function went on running slow code and its zone stayed, until another one
// happened to finish during a call or a full collection threw both away. On a
// page at rest that was 70 MB.
//
// So the flags are read before the lock is taken and asked for again after.
class CodeWaiting {
 public:
  explicit CodeWaiting(Isolate* iso)
      : guard_(reinterpret_cast<internal::StackGuard*>(
            reinterpret_cast<char*>(iso) +
            internal::Internals::kIsolateStackGuardOffset)) {
    if (!guard_->CheckInterrupt(kAny)) {
      return;
    }
    for (auto flag : kFlags) {
      if (guard_->CheckInterrupt(flag)) {
        waiting_ |= flag;
      }
    }
  }
  // restore asks again, with the lock held.
  void restore() {
    for (auto flag : kFlags) {
      if (waiting_ & flag) {
        guard_->RequestInterrupt(flag);
      }
    }
  }

 private:
  static constexpr internal::StackGuard::InterruptFlag kFlags[] = {
      internal::StackGuard::INSTALL_CODE,
      internal::StackGuard::INSTALL_BASELINE_CODE,
      internal::StackGuard::INSTALL_MAGLEV_CODE};
  static constexpr auto kAny = static_cast<internal::StackGuard::InterruptFlag>(
      kFlags[0] | kFlags[1] | kFlags[2]);
  internal::StackGuard* guard_;
  uint32_t waiting_ = 0;
};

// IsolateEntry is a Locker and an Isolate::Scope, or nothing when this thread
// is already inside the isolate: a binding that asks V8 something from within
// a callback. An isolate is only ever entered here behind its Locker, so one
// that is the thread's current isolate is one the thread has locked.
class IsolateEntry {
 public:
  explicit IsolateEntry(Isolate* iso) {
    if (Isolate::TryGetCurrent() != iso) {
      CodeWaiting code(iso);
      new (&locker_) Locker(iso);
      iso->Enter();
      iso_ = iso;
      code.restore();
    }
  }
  ~IsolateEntry() {
    if (iso_ != nullptr) {
      iso_->Exit();
      reinterpret_cast<Locker*>(&locker_)->~Locker();
    }
  }
  IsolateEntry(const IsolateEntry&) = delete;
  IsolateEntry& operator=(const IsolateEntry&) = delete;

 private:
  alignas(Locker) char locker_[sizeof(Locker)];
  Isolate* iso_ = nullptr;
};

#define ISOLATE_SCOPE(iso)       \
  IsolateEntry iso_entry(iso);   \
  HandleScope handle_scope(iso);

#define ISOLATE_SCOPE_INTERNAL_CONTEXT(iso) \
  ISOLATE_SCOPE(iso);                       \
  m_ctx* ctx = isolateInternalContext(iso);

void Init() {
#ifdef _WIN32
  V8::InitializeExternalStartupData(".");
#endif
  V8::InitializePlatform(default_platform.get());
  V8::Initialize();

  default_allocator = new BoundedArrayBufferAllocator(kMaxArrayBufferBytes);
  return;
}

// finishIsolateInit performs the isolate setup that is shared between
// NewIsolate and NewIsolateWithOptions: locker / handle scope, capture
// stack traces, and an internal Context registered as slot 0 data so
// later cgo entrypoints can recover it via isolateInternalContext.
//
// It also registers the dynamic-import and import.meta host hooks. These
// fire only when JS actually uses import() or import.meta, so registering
// them unconditionally is free for isolates that never touch modules.
static MaybeLocal<Promise> hostImportModuleDynamically(
    Local<Context> context, Local<Data> host_defined_options,
    Local<Value> resource_name, Local<String> specifier,
    Local<FixedArray> import_attributes);
static void hostInitializeImportMeta(Local<Context> context,
                                     Local<Module> module,
                                     Local<Object> meta);
static void deliverCollectedTokens(Isolate* iso, GCType, GCCallbackFlags);
static void finishIsolateInit(Isolate* iso) {
  Locker locker(iso);
  Isolate::Scope isolate_scope(iso);
  HandleScope handle_scope(iso);

  iso->SetCaptureStackTraceForUncaughtExceptions(true);
  iso->SetHostImportModuleDynamicallyCallback(hostImportModuleDynamically);
  iso->SetHostInitializeImportMetaObjectCallback(hostInitializeImportMeta);

  m_ctx* ctx = new m_ctx;
  ctx->ptr.Reset(iso, Context::New(iso));
  ctx->iso = iso;
  iso->SetData(0, ctx);
  iso->AddGCEpilogueCallback(deliverCollectedTokens);
}

IsolatePtr NewIsolate() {
  Isolate::CreateParams params;
  params.array_buffer_allocator = default_allocator;
  Isolate* iso = Isolate::New(params);
  finishIsolateInit(iso);
  return iso;
}

// NewIsolateWithOptions surfaces v8::Isolate::CreateParams::constraints so
// callers can set the initial / max old-generation and max young-generation
// sizes per isolate. Setting initial_old_space_bytes makes V8 commit the
// requested size at isolate creation rather than growing on demand — this
// matters on Windows under memory pressure where peak-time VirtualAlloc
// can be denied. See docs/v8-windows-oom.md in the deskbot repo.
//
// Any opts field set to 0 is left at the V8 default. Existing callers can
// continue using NewIsolate() with no behavior change.
IsolatePtr NewIsolateWithOptions(IsolateOptions opts) {
  Isolate::CreateParams params;
  params.array_buffer_allocator = default_allocator;
  if (opts.max_old_space_bytes > 0) {
    params.constraints.set_max_old_generation_size_in_bytes(
        opts.max_old_space_bytes);
  }
  if (opts.initial_old_space_bytes > 0) {
    params.constraints.set_initial_old_generation_size_in_bytes(
        opts.initial_old_space_bytes);
  }
  if (opts.max_young_space_bytes > 0) {
    params.constraints.set_max_young_generation_size_in_bytes(
        opts.max_young_space_bytes);
  }
  Isolate* iso = Isolate::New(params);
  finishIsolateInit(iso);
  return iso;
}

static inline m_ctx* isolateInternalContext(Isolate* iso) {
  return static_cast<m_ctx*>(iso->GetData(0));
}

// contextOf is goContext without the crossing for a context already found
// once: every call V8 makes into Go resolves the context it runs in, and the
// answer changes only when a context closes, which is where it is forgotten
// (ContextFree). The isolate's lock is held.
static m_ctx* contextOf(Isolate* iso, int ref) {
  m_ctx* internal = isolateInternalContext(iso);
  if (internal == nullptr) {
    return goContext(ref);
  }
  auto& slot = internal->recent[ref & (m_ctx::kRecent - 1)];
  if (slot.ctx != nullptr && slot.ref == ref) {
    return slot.ctx;
  }
  m_ctx* ctx = goContext(ref);
  if (ctx != nullptr && ctx->iso == iso) {
    if (slot.ctx != nullptr) {
      slot.ctx->filed = nullptr;
    }
    slot.ref = ref;
    slot.ctx = ctx;
    ctx->filed = &slot.ctx;
  }
  return ctx;
}

// describe says what a value is, and the small number it holds, for the Go
// side to answer its type questions from without a crossing each
// (Value.kind).
static inline void describe(Local<Value> v, ValueNote* note) {
  note->num = 0;
  if (v->IsUndefined()) {
    note->kind = NoteKnown | NoteUndefined;
  } else if (v->IsNull()) {
    note->kind = NoteKnown | NoteNull;
  } else if (v->IsString()) {
    note->kind = NoteKnown | NoteString;
  } else if (v->IsTrue()) {
    note->kind = NoteKnown | NoteBool;
    note->num = 1;
  } else if (v->IsFalse()) {
    note->kind = NoteKnown | NoteBool;
  } else if (v->IsInt32()) {
    note->kind = NoteKnown | NoteNumber | NoteInt32;
    note->num = v.As<Int32>()->Value();
  } else if (v->IsObject()) {
    note->kind = NoteKnown | NoteObject;
    Local<Object> obj = v.As<Object>();
    if (obj->InternalFieldCount() > 0) {
      Local<Data> field = obj->GetInternalField(0);
      if (!field.IsEmpty() && field->IsValue() &&
          field.As<Value>()->IsInt32()) {
        note->kind |= NoteField;
        note->num = field.As<Value>().As<Int32>()->Value();
      }
    } else if (v->IsFunction()) {
      note->kind |= NoteFunction;
    }
  } else if (v->IsNumber()) {
    note->kind = NoteKnown | NoteNumber;
  } else {
    note->kind = NoteKnown;
  }
}

// CallValues is a callback's receiver and arguments as the Go side sees them:
// borrowed for the call, and settled when it is over -- freed where the
// callback gave them up (release), made the Go side's own where it did not.
struct CallValues {
  CallValues(Isolate* iso, m_ctx* ctx, ValuePtr* slots, ValueNote* notes)
      : iso_(iso), ctx_(ctx), slots_(slots), notes_(notes) {}
  void add(Local<Value> v) {
    m_value* val = new m_value;
    val->id = 0;
    val->iso = iso_;
    val->ctx = ctx_;
    val->ptr.Borrow(iso_, v);
    val->home = &slots_[n_];
    slots_[n_] = tracked_value(ctx_, val);
    describe(v, &notes_[n_]);
    n_++;
  }
  ~CallValues() {
    for (int i = 0; i < n_; i++) {
      m_value* val = slots_[i];
      if (val == nullptr) {
        continue;  // released during the call, or its context was closed
      }
      if (release) {
        if (val->id != 0 && val->ctx != nullptr) {
          val->ctx->vals.remove(val);
        }
        val->ptr.Reset();
        delete val;
      } else {
        val->ptr.Keep();
        val->home = nullptr;
      }
    }
  }
  CallValues(const CallValues&) = delete;
  CallValues& operator=(const CallValues&) = delete;

  int release = 0;

 private:
  Isolate* iso_;
  m_ctx* ctx_;
  ValuePtr* slots_;
  ValueNote* notes_;
  int n_ = 0;
};

void IsolatePerformMicrotaskCheckpoint(IsolatePtr iso) {
  ISOLATE_SCOPE(iso)
  iso->PerformMicrotaskCheckpoint();
}

void IsolateSetMicrotasksPolicy(IsolatePtr iso, int policy) {
  if (iso == nullptr) {
    return;
  }
  ISOLATE_SCOPE(iso)
  iso->SetMicrotasksPolicy(policy != 0 ? v8::MicrotasksPolicy::kExplicit
                                        : v8::MicrotasksPolicy::kAuto);
}

struct contextExtensions;
static std::unordered_map<Isolate*, contextExtensions>& isolateExtensions();

void IsolateDispose(IsolatePtr iso) {
  if (iso == nullptr) {
    return;
  }
  m_ctx* internal = isolateInternalContext(iso);
  // Nothing the disposal collects may look for it (weakTokenCallback).
  iso->SetData(0, nullptr);
  ContextFree(internal);
  // A later isolate can be allocated at the same address.
  isolateExtensions().erase(iso);

  iso->Dispose();
}

void IsolateTerminateExecution(IsolatePtr iso) {
  iso->TerminateExecution();
}

int IsolateIsExecutionTerminating(IsolatePtr iso) {
  return iso->IsExecutionTerminating();
}

// nearHeapLimitTrampoline is V8's required signature; it forwards to the
// Go-side callback exported by isolate.go (goNearHeapLimitCallback). The
// callback may return current_heap_limit unchanged (V8 will then OOM as
// usual), or a larger value to grow the cap, or a smaller value to allow
// V8 to restore the limit later.
size_t nearHeapLimitTrampoline(void* data,
                                size_t current_heap_limit,
                                size_t initial_heap_limit) {
  IsolatePtr iso = static_cast<IsolatePtr>(data);
  return goNearHeapLimitCallback(iso,
                                  current_heap_limit,
                                  initial_heap_limit);
}

void IsolateAddNearHeapLimitCallback(IsolatePtr iso) {
  if (iso == nullptr) {
    return;
  }
  // Pass the IsolatePtr as the data so the Go callback can identify which
  // isolate is firing without us maintaining a separate registry.
  iso->AddNearHeapLimitCallback(nearHeapLimitTrampoline,
                                 static_cast<void*>(iso));
}

void IsolateRemoveNearHeapLimitCallback(IsolatePtr iso, size_t heap_limit) {
  if (iso == nullptr) {
    return;
  }
  iso->RemoveNearHeapLimitCallback(nearHeapLimitTrampoline, heap_limit);
}

void IsolateAutomaticallyRestoreInitialHeapLimit(IsolatePtr iso,
                                                  double threshold) {
  if (iso == nullptr) {
    return;
  }
  iso->AutomaticallyRestoreInitialHeapLimit(threshold);
}

// promiseRejectTrampoline has the signature V8 requires
// (void(*)(PromiseRejectMessage)). It is registered per-isolate via
// Isolate::SetPromiseRejectCallback and fires whenever a promise is
// rejected (event kPromiseRejectWithNoHandler) or a handler is attached
// after rejection (kPromiseHandlerAddedAfterReject), etc.
//
// V8 invokes the callback during JS execution on the firing isolate, so
// Isolate::GetCurrent() recovers it without a data parameter (the V8
// callback type has none). The rejection value is wrapped in a transient
// m_value whose Global<Value> keeps it alive for the Go callback's
// synchronous read. The wrapper is freed immediately after the callback
// returns — callers must NOT retain the ValuePtr.
void promiseRejectTrampoline(PromiseRejectMessage msg) {
  Isolate* iso = Isolate::GetCurrent();
  ISOLATE_SCOPE(iso)
  m_ctx* ctx = isolateInternalContext(iso);
  Local<Context> local_ctx = ctx->ptr.Get(iso);
  Context::Scope context_scope(local_ctx);

  // V8 gives no value for kPromiseHandlerAddedAfterReject; undefined stands
  // in, so a callback may read it without meeting an empty handle.
  Local<Value> reason = msg.GetValue();
  if (reason.IsEmpty()) {
    reason = Undefined(iso);
  }
  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(iso, reason);

  // The promise itself, transient like the value, and the ref of the context
  // it was created in (0 when that is not a context v8go made): what an
  // embedder needs to keep the HTML standard's per-global lists of rejected
  // promises, and to fire unhandledrejection/rejectionhandled with the
  // promise the page holds rather than a description of it.
  Local<Promise> promise = msg.GetPromise();
  m_value* prom = new m_value;
  prom->id = 0;
  prom->iso = iso;
  prom->ctx = ctx;
  prom->ptr = Global<Value>(iso, promise);
  int ctx_ref = 0;
  Local<Context> creation;
  if (!promise.IsEmpty() &&
      promise->GetCreationContext(iso).ToLocal(&creation)) {
    Local<Value> ref_val = creation->GetEmbedderData(1);
    if (!ref_val.IsEmpty() && ref_val->IsInt32()) {
      ctx_ref = ref_val.As<Integer>()->Value();
    }
  }

  goPromiseRejectCallback(iso, static_cast<int>(msg.GetEvent()), val, prom,
                          ctx_ref);

  val->ptr.Reset();
  delete val;
  prom->ptr.Reset();
  delete prom;
}

}  // extern "C" -- the trampoline returns a C++ type

// codeGenerationTrampoline is V8's ModifyCodeGenerationFromStringsCallback2. V8
// asks it only for a context whose AllowCodeGenerationFromStrings is false, so
// the answer is always "refuse"; the call exists so the embedder hears of the
// refusal (a Content Security Policy violation report) with the context's ref.
ModifyCodeGenerationFromStringsResult codeGenerationTrampoline(
    Local<Context> context,
    Local<Value> source,
    bool is_code_like) {
  // eval of a non-string is the identity and compiles nothing: allowed, with
  // no source, which is what makes V8 hand the value back (Chromium's answer,
  // and the order the standard's eval-typecheck-callout test pins).
  if (source.IsEmpty() || !source->IsString()) {
    ModifyCodeGenerationFromStringsResult identity;
    identity.codegen_allowed = true;
    return identity;
  }
  int ctx_ref = 0;
  Local<Value> ref_val = context->GetEmbedderData(1);
  if (!ref_val.IsEmpty() && ref_val->IsInt32()) {
    ctx_ref = ref_val.As<Integer>()->Value();
  }
  goCodeGenerationRefused(Isolate::GetCurrent(), ctx_ref);
  return ModifyCodeGenerationFromStringsResult();
}

// codeGenerationCheckTrampoline is ModifyCodeGenerationFromStringsCallback2
// handing the decision to Go (goCodeGenerationCheck): the source as a
// transient value and whether V8 found it code-like. Go answers allowed or
// not, and may name the source to compile instead (out, malloc'd, UTF-8) —
// which is how a code-like object, which V8 cannot compile itself, becomes
// the text it stands for.
ModifyCodeGenerationFromStringsResult codeGenerationCheckTrampoline(
    Local<Context> context,
    Local<Value> source,
    bool is_code_like) {
  Isolate* iso = Isolate::GetCurrent();
  int ctx_ref = 0;
  Local<Value> ref_val = context->GetEmbedderData(1);
  if (!ref_val.IsEmpty() && ref_val->IsInt32()) {
    ctx_ref = ref_val.As<Integer>()->Value();
  }
  m_ctx* ctx = ctx_ref != 0 ? goContext(ctx_ref) : nullptr;
  ModifyCodeGenerationFromStringsResult result;
  if (ctx == nullptr || source.IsEmpty()) {
    // Not a context v8go made: keep V8's identity answer for a non-string.
    result.codegen_allowed = source.IsEmpty() || !source->IsString();
    return result;
  }
  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(iso, source);
  char* out = nullptr;
  int out_len = 0;
  int allowed = goCodeGenerationCheck(iso, ctx_ref, val, is_code_like ? 1 : 0,
                                      &out, &out_len);
  val->ptr.Reset();
  delete val;
  result.codegen_allowed = allowed != 0;
  if (out != nullptr) {
    if (result.codegen_allowed) {
      Local<String> text;
      if (String::NewFromUtf8(iso, out, NewStringType::kNormal, out_len)
              .ToLocal(&text)) {
        result.modified_source = text;
      }
    }
    free(out);
  }
  return result;
}

// wasmCodeGenerationTrampoline is AllowWasmCodeGenerationCallback handing
// the decision to Go (goWasmCodeGenerationCheck) with the context's ref.
bool wasmCodeGenerationTrampoline(Local<Context> context, Local<String> source) {
  int ctx_ref = 0;
  Local<Value> ref_val = context->GetEmbedderData(1);
  if (!ref_val.IsEmpty() && ref_val->IsInt32()) {
    ctx_ref = ref_val.As<Integer>()->Value();
  }
  return goWasmCodeGenerationCheck(Isolate::GetCurrent(), ctx_ref) != 0;
}

extern "C" {

void IsolateSetWasmCodeGenerationCheckCallback(IsolatePtr iso) {
  if (iso == nullptr) {
    return;
  }
  ISOLATE_SCOPE(iso)
  iso->SetAllowWasmCodeGenerationCallback(wasmCodeGenerationTrampoline);
}

void IsolateSetCodeGenerationCheckCallback(IsolatePtr iso) {
  if (iso == nullptr) {
    return;
  }
  ISOLATE_SCOPE(iso)
  iso->SetModifyCodeGenerationFromStringsCallback(codeGenerationCheckTrampoline);
}

void IsolateSetCodeGenerationRefusedCallback(IsolatePtr iso) {
  if (iso == nullptr) {
    return;
  }
  ISOLATE_SCOPE(iso)
  iso->SetModifyCodeGenerationFromStringsCallback(codeGenerationTrampoline);
}

void IsolateSetPromiseRejectCallback(IsolatePtr iso) {
  if (iso == nullptr) {
    return;
  }
  ISOLATE_SCOPE(iso)
  iso->SetPromiseRejectCallback(promiseRejectTrampoline);
}

/********** Dynamic import() and import.meta host hooks **********/

// recoverModuleContext maps the firing Local<Context> back to its m_ctx via
// the same ctx_ref slot the FunctionTemplate callback uses (embedder data
// slot 1). Returns nullptr for contexts v8go did not create.
static m_ctx* recoverModuleContext(Local<Context> context) {
  Local<Value> ref_val = context->GetEmbedderData(1);
  if (ref_val.IsEmpty() || !ref_val->IsInt32()) {
    return nullptr;
  }
  return goContext(ref_val.As<Integer>()->Value());
}

// compileRegistryModule looks up |specifier| in the context's module registry
// and returns a freshly-compiled, uninstantiated Module. An empty MaybeLocal
// means miss or compile failure; for nested static imports V8 turns that into
// a SyntaxError at instantiation time.
static MaybeLocal<Module> compileRegistryModule(Local<Context> context,
                                                Local<String> specifier) {
  Isolate* iso = Isolate::GetCurrent();
  m_ctx* ctx = recoverModuleContext(context);
  if (ctx == nullptr) {
    return MaybeLocal<Module>();
  }
  String::Utf8Value spec_utf8(iso, specifier);
  const char* spec_cstr = *spec_utf8 ? *spec_utf8 : "";
  // The module map first: a specifier already compiled resolves to the same
  // record, which is what makes a repeated import share one evaluation
  // instead of starting another.
  auto cached = ctx->moduleRecords.find(spec_cstr);
  if (cached != ctx->moduleRecords.end()) {
    return cached->second.Get(iso);
  }
  auto it = ctx->modules.find(spec_cstr);
  if (it == ctx->modules.end()) {
    return MaybeLocal<Module>();
  }
  Local<String> src;
  if (!String::NewFromUtf8(iso, it->second.data(), NewStringType::kNormal,
                           static_cast<int>(it->second.size()))
           .ToLocal(&src)) {
    return MaybeLocal<Module>();
  }
  // is_module=true is the 9th positional ScriptOrigin argument; CompileModule
  // requires a module-flagged origin.
  ScriptOrigin origin(specifier, 0, 0, false, -1, Local<Value>(), false, false,
                      true);
  ScriptCompiler::Source sc_source(src, origin);
  Local<Module> module;
  if (!ScriptCompiler::CompileModule(iso, &sc_source).ToLocal(&module)) {
    return MaybeLocal<Module>();
  }
  // Recorded before instantiation, so a module that imports itself finds the
  // record already there rather than compiling a second one.
  ctx->moduleRecords[spec_cstr].Reset(iso, module);
  return module;
}

// resolveModuleCallback satisfies Module::InstantiateModule for nested static
// imports inside a registered module. V8 drives the recursive instantiation;
// this callback only hands back a compiled module for each request.
static MaybeLocal<Module> resolveModuleCallback(
    Local<Context> context, Local<String> specifier,
    Local<FixedArray> /*import_attributes*/, Local<Module> /*referrer*/) {
  MaybeLocal<Module> module = compileRegistryModule(context, specifier);
  // A miss throws nothing of its own, and V8 then fails the instantiation
  // with no exception at all: import() had nothing to reject with.
  Isolate* iso = Isolate::GetCurrent();
  if (module.IsEmpty() && !iso->HasPendingException()) {
    String::Utf8Value spec_utf8(iso, specifier);
    std::string message = "Cannot find module '";
    message += *spec_utf8 ? *spec_utf8 : "";
    message += "'";
    iso->ThrowException(Exception::TypeError(
        String::NewFromUtf8(iso, message.c_str(), NewStringType::kNormal)
            .ToLocalChecked()));
  }
  return module;
}

// caughtOrError is what a failed step rejects import() with: the exception it
// threw, or an Error when it failed without one (a context closed before a
// deferred evaluation ran has no module registry left to compile from).
static Local<Value> caughtOrError(Isolate* iso, TryCatch& try_catch) {
  if (try_catch.HasCaught() && !try_catch.Exception().IsEmpty()) {
    return try_catch.Exception();
  }
  return Exception::Error(
      String::NewFromUtf8Literal(iso, "the module could not be evaluated"));
}

// evaluateDynamicImport is import()'s second half: the registry module under
// |key| compiled (or found in the module map), instantiated, evaluated, and
// the promise settled with its namespace or its error.
static MaybeLocal<Promise> evaluateDynamicImport(
    Local<Context> context, Local<Promise::Resolver> resolver,
    Local<String> specifier, TryCatch& try_catch) {
  Isolate* compile_iso = Isolate::GetCurrent();
  m_ctx* compile_ctx = recoverModuleContext(context);
  std::string compile_key;
  if (compile_ctx != nullptr) {
    String::Utf8Value key_utf8(compile_iso, specifier);
    compile_key = *key_utf8 ? *key_utf8 : "";
    auto failed = compile_ctx->moduleCompileErrors.find(compile_key);
    if (failed != compile_ctx->moduleCompileErrors.end()) {
      resolver->Reject(context, failed->second.Get(compile_iso)).Check();
      return resolver->GetPromise();
    }
  }
  Local<Module> module;
  if (!compileRegistryModule(context, specifier).ToLocal(&module)) {
    Local<Value> failure = caughtOrError(compile_iso, try_catch);
    if (compile_ctx != nullptr && try_catch.HasCaught() &&
        compile_ctx->modules.find(compile_key) != compile_ctx->modules.end()) {
      compile_ctx->moduleCompileErrors[compile_key].Reset(compile_iso, failure);
    }
    resolver->Reject(context, failure).Check();
    return resolver->GetPromise();
  }

  // A record already past instantiation is not instantiated again, and one
  // already evaluating or evaluated is not evaluated again — that is the
  // whole point of the module map, and it is what stops a self-import from
  // re-entering. An evaluating module (the cycle case) resolves with its
  // namespace, which is the live binding object the spec hands back.
  Module::Status status = module->GetStatus();
  if (status == Module::kErrored) {
    resolver->Reject(context, module->GetException()).Check();
    return resolver->GetPromise();
  }
  if (status == Module::kUninstantiated) {
    if (!module->InstantiateModule(context, resolveModuleCallback)
             .FromMaybe(false)) {
      resolver
          ->Reject(context, caughtOrError(Isolate::GetCurrent(), try_catch))
          .Check();
      return resolver->GetPromise();
    }
    status = module->GetStatus();
  }

  // Evaluate returns a Promise per spec. A module without top-level await
  // settles it synchronously; a module-level throw lands in kErrored (not in
  // try_catch), so the status must be inspected explicitly.
  //
  // A module with top-level await (or one importing such a module) settles
  // it later, and import() settles with it: resolving with the namespace at
  // once handed out bindings still in their TDZ and swallowed a rejected
  // await. An evaluated module is evaluated again for the same reason, as
  // HTML's import() does: Evaluate answers the promise its evaluation
  // already has, which is still pending while an await in it is.
  if (status == Module::kInstantiated || status == Module::kEvaluated) {
    Local<Value> evaluation;
    if (!module->Evaluate(context).ToLocal(&evaluation)) {
      resolver
          ->Reject(context, caughtOrError(Isolate::GetCurrent(), try_catch))
          .Check();
      return resolver->GetPromise();
    }
    // The evaluation's own promise is the module's, not the page's: its
    // rejection is handed to import()'s promise, which the page handles or
    // not. Left unhandled it raised a second, unhandled rejection the page
    // never made (testharness reports it as a harness error).
    if (evaluation->IsPromise()) {
      evaluation.As<Promise>()->MarkAsHandled();
    }
    if (module->GetStatus() == Module::kErrored) {
      resolver->Reject(context, module->GetException()).Check();
      return resolver->GetPromise();
    }
    if (evaluation->IsPromise()) {
      Local<Promise> promise = evaluation.As<Promise>();
      switch (promise->State()) {
        case Promise::kRejected:
          resolver->Reject(context, promise->Result()).Check();
          return resolver->GetPromise();
        case Promise::kPending: {
          Isolate* iso = Isolate::GetCurrent();
          Local<Array> data = Array::New(iso, 2);
          data->Set(context, 0, resolver).Check();
          data->Set(context, 1, module->GetModuleNamespace()).Check();
          Local<Function> fulfilled;
          Local<Function> rejected;
          if (!Function::New(
                   context,
                   [](const FunctionCallbackInfo<Value>& info) {
                     Local<Context> c = info.GetIsolate()->GetCurrentContext();
                     Local<Array> d = info.Data().As<Array>();
                     d->Get(c, 0)
                         .ToLocalChecked()
                         .As<Promise::Resolver>()
                         ->Resolve(c, d->Get(c, 1).ToLocalChecked())
                         .Check();
                   },
                   data)
                   .ToLocal(&fulfilled) ||
              !Function::New(
                   context,
                   [](const FunctionCallbackInfo<Value>& info) {
                     Local<Context> c = info.GetIsolate()->GetCurrentContext();
                     Local<Array> d = info.Data().As<Array>();
                     d->Get(c, 0)
                         .ToLocalChecked()
                         .As<Promise::Resolver>()
                         ->Reject(c, info[0])
                         .Check();
                   },
                   data)
                   .ToLocal(&rejected) ||
              promise->Then(context, fulfilled, rejected).IsEmpty()) {
            Local<Value> failure = try_catch.HasCaught()
                                       ? try_catch.Exception()
                                       : Undefined(iso).As<Value>();
            resolver->Reject(context, failure).Check();
          }
          return resolver->GetPromise();
        }
        default:
          break;
      }
    }
  }

  resolver->Resolve(context, module->GetModuleNamespace()).Check();
  return resolver->GetPromise();
}

// deferDynamicImport runs evaluateDynamicImport as a microtask rather than
// inside the import() call. HTML's import() links and evaluates in a reaction
// to the load promise, so a module importing a sibling the graph has fetched
// but not yet evaluated finishes its own body first: evaluating at once ran
// the sibling ahead of the importer, out of the graph's depth-first order.
static MaybeLocal<Promise> deferDynamicImport(Local<Context> context,
                                              Local<Promise::Resolver> resolver,
                                              Local<String> key) {
  Isolate* iso = Isolate::GetCurrent();
  Local<Array> data = Array::New(iso, 2);
  data->Set(context, 0, resolver).Check();
  data->Set(context, 1, key).Check();
  Local<Function> task;
  if (!Function::New(
           context,
           [](const FunctionCallbackInfo<Value>& info) {
             Isolate* iso = info.GetIsolate();
             Local<Context> c = iso->GetCurrentContext();
             Local<Array> d = info.Data().As<Array>();
             Local<Promise::Resolver> r =
                 d->Get(c, 0).ToLocalChecked().As<Promise::Resolver>();
             Local<String> k = d->Get(c, 1).ToLocalChecked().As<String>();
             TryCatch try_catch(iso);
             evaluateDynamicImport(c, r, k, try_catch);
           },
           data)
           .ToLocal(&task)) {
    return MaybeLocal<Promise>();
  }
  iso->EnqueueMicrotask(task);
  return resolver->GetPromise();
}

// deferDynamicImportFailure rejects import() from a microtask too, so calls
// settle in the order they were made whether they fail or not.
static MaybeLocal<Promise> deferDynamicImportFailure(
    Local<Context> context,
    Local<Promise::Resolver> resolver,
    Local<Value> error) {
  Isolate* iso = Isolate::GetCurrent();
  Local<Array> data = Array::New(iso, 2);
  data->Set(context, 0, resolver).Check();
  data->Set(context, 1, error).Check();
  Local<Function> task;
  if (!Function::New(
           context,
           [](const FunctionCallbackInfo<Value>& info) {
             Local<Context> c = info.GetIsolate()->GetCurrentContext();
             Local<Array> d = info.Data().As<Array>();
             d->Get(c, 0)
                 .ToLocalChecked()
                 .As<Promise::Resolver>()
                 ->Reject(c, d->Get(c, 1).ToLocalChecked())
                 .Check();
           },
           data)
           .ToLocal(&task)) {
    resolver->Reject(context, error).Check();
    return resolver->GetPromise();
  }
  iso->EnqueueMicrotask(task);
  return resolver->GetPromise();
}

// hostImportModuleDynamically is the isolate-level host hook fired by
// `await import(specifier)`. For an in-memory registry the module resolves
// synchronously: compile -> instantiate -> evaluate -> resolve the returned
// promise with the module namespace.
static MaybeLocal<Promise> hostImportModuleDynamically(
    Local<Context> context, Local<Data> /*host_defined_options*/,
    Local<Value> resource_name, Local<String> specifier,
    Local<FixedArray> import_attributes) {
  Isolate* iso = Isolate::GetCurrent();
  ISOLATE_SCOPE(iso)
  Context::Scope context_scope(context);
  TryCatch try_catch(iso);

  Local<Promise::Resolver> resolver;
  if (!Promise::Resolver::New(context).ToLocal(&resolver)) {
    return MaybeLocal<Promise>();
  }

  String::Utf8Value spec_utf8(iso, specifier);
  const char* spec_cstr = *spec_utf8 ? *spec_utf8 : "";
  m_ctx* ctx = recoverModuleContext(context);
  // The embedder's resolver below is Go, and it runs with this context's
  // module registry in hand.
  ContextUse ctx_use(ctx);
  // The embedder's import() resolver, when it has one, answers every call
  // with its import attributes: the registry key of the module it names (a
  // module is its URL AND its type, so one URL can be two keys), or an error
  // of the kind HTML specifies, which the promise is rejected with.
  if (ctx != nullptr) {
    std::vector<std::string> attr_strings;
    if (!import_attributes.IsEmpty()) {
      int length = import_attributes->Length();
      for (int i = 0; i + 1 < length; i += 2) {
        Local<Data> key_data = import_attributes->Get(i);
        Local<Data> value_data = import_attributes->Get(i + 1);
        if (!key_data->IsValue() || !value_data->IsValue()) {
          continue;
        }
        String::Utf8Value key_utf8(iso, key_data.As<Value>());
        String::Utf8Value value_utf8(iso, value_data.As<Value>());
        attr_strings.emplace_back(*key_utf8 ? *key_utf8 : "");
        attr_strings.emplace_back(*value_utf8 ? *value_utf8 : "");
      }
    }
    std::vector<char*> attr_ptrs;
    for (auto& a : attr_strings) {
      attr_ptrs.push_back(const_cast<char*>(a.c_str()));
    }
    String::Utf8Value referrer_utf8(iso, resource_name);
    const char* referrer_cstr = *referrer_utf8 ? *referrer_utf8 : "";
    char* out_key = nullptr;
    int out_err_kind = 0;
    char* out_err_msg = nullptr;
    long long out_ticket = 0;
    int handled = goResolveDynamicImport(
        ctx, const_cast<char*>(spec_cstr), const_cast<char*>(referrer_cstr),
        attr_ptrs.empty() ? nullptr : attr_ptrs.data(),
        static_cast<int>(attr_strings.size() / 2), &out_key, &out_err_kind,
        &out_err_msg, &out_ticket);
    if (handled == 2) {
      Local<String> msg =
          String::NewFromUtf8(iso, out_err_msg ? out_err_msg : "",
                              NewStringType::kNormal)
              .ToLocalChecked();
      free(out_err_msg);
      Local<Value> error;
      switch (out_err_kind) {
        case 1:
          error = Exception::TypeError(msg);
          break;
        case 2:
          error = Exception::SyntaxError(msg);
          break;
        default:
          error = Exception::Error(msg);
      }
      return deferDynamicImportFailure(context, resolver, error);
    }
    if (handled == 3) {
      // The embedder loads the module from a later task and settles the
      // promise then: HTML's import() does not finish inside the microtask
      // checkpoint it was called in.
      ctx->pendingImports[out_ticket].Reset(iso, resolver);
      return resolver->GetPromise();
    }
    if (handled == 1) {
      std::string key = out_key ? std::string(out_key) : std::string(spec_cstr);
      free(out_key);
      if (ctx->modules.find(key) == ctx->modules.end() &&
          ctx->moduleRecords.find(key) == ctx->moduleRecords.end()) {
        std::string errmsg = "Failed to fetch dynamically imported module: ";
        errmsg += spec_cstr;
        return deferDynamicImportFailure(
            context, resolver,
            Exception::TypeError(String::NewFromUtf8(iso, errmsg.c_str(),
                                                     NewStringType::kNormal)
                                     .ToLocalChecked()));
      }
      Local<String> key_str;
      if (!String::NewFromUtf8(iso, key.c_str(), NewStringType::kNormal)
               .ToLocal(&key_str)) {
        return MaybeLocal<Promise>();
      }
      return deferDynamicImport(context, resolver, key_str);
    }
  }
  // A specifier the registry has never seen is offered to the embedder's
  // resolver before it is called missing: a bundler's runtime composes chunk
  // URLs as it goes, so the registry cannot be complete in advance. The
  // resolver fetches and registers, and the second lookup finds it.
  if (ctx != nullptr && ctx->modules.find(spec_cstr) == ctx->modules.end()) {
    String::Utf8Value referrer_utf8(iso, resource_name);
    const char* referrer_cstr = *referrer_utf8 ? *referrer_utf8 : "";
    goResolveModule(ctx, const_cast<char*>(spec_cstr),
                    const_cast<char*>(referrer_cstr));
  }
  if (ctx == nullptr ||
      ctx->modules.find(spec_cstr) == ctx->modules.end()) {
    std::string errmsg = "Cannot find module '";
    errmsg += spec_cstr;
    errmsg += "'";
    Local<String> msg;
    if (!String::NewFromUtf8(iso, errmsg.c_str(), NewStringType::kNormal)
             .ToLocal(&msg)) {
      return MaybeLocal<Promise>();
    }
    return deferDynamicImportFailure(context, resolver, Exception::Error(msg));
  }

  return deferDynamicImport(context, resolver, specifier);
}

// importMetaResolve is import.meta.resolve(specifier): the specifier
// converted to a string, resolved by the embedder against the module's URL
// (the function's data), and either the resolved URL or a TypeError.
static void importMetaResolve(const FunctionCallbackInfo<Value>& info) {
  Isolate* iso = info.GetIsolate();
  HandleScope handle_scope(iso);
  Local<Context> context = iso->GetCurrentContext();
  Local<Value> arg =
      info.Length() > 0 ? info[0] : Undefined(iso).As<Value>();
  Local<String> specifier;
  if (!arg->ToString(context).ToLocal(&specifier)) {
    return;  // the conversion threw; the exception propagates
  }
  m_ctx* ctx = recoverModuleContext(context);
  if (ctx == nullptr) {
    return;
  }
  ContextUse ctx_use(ctx);
  String::Utf8Value spec_utf8(iso, specifier);
  String::Utf8Value url_utf8(iso, info.Data());
  char* out = nullptr;
  char* err = nullptr;
  int result = goResolveImportMeta(
      ctx, const_cast<char*>(*spec_utf8 ? *spec_utf8 : ""),
      const_cast<char*>(*url_utf8 ? *url_utf8 : ""), &out, &err);
  if (result == 1) {
    Local<String> resolved;
    bool made = String::NewFromUtf8(iso, out ? out : "", NewStringType::kNormal)
                    .ToLocal(&resolved);
    free(out);
    if (made) {
      info.GetReturnValue().Set(resolved);
    }
    return;
  }
  Local<String> msg =
      String::NewFromUtf8(iso, err ? err : "Failed to resolve module specifier",
                          NewStringType::kNormal)
          .ToLocalChecked();
  free(err);
  iso->ThrowException(Exception::TypeError(msg));
}

// hostInitializeImportMeta is fired the first time a module touches
// import.meta. We populate `url` from the resource_name the module was
// compiled with (the specifier), matching how browsers set it to the
// module's resolved URL.
static void hostInitializeImportMeta(Local<Context> context,
                                     Local<Module> module,
                                     Local<Object> meta) {
  Isolate* iso = Isolate::GetCurrent();
  ISOLATE_SCOPE(iso)
  Context::Scope context_scope(context);

  Local<Value> resource = module->GetResourceName();
  Local<Value> url_val;
  if (resource.IsEmpty() || resource->IsUndefined()) {
    url_val = String::NewFromUtf8(iso, "v8go://module", NewStringType::kNormal)
                  .ToLocalChecked();
  } else {
    url_val = resource;
  }
  Local<String> url_key;
  if (!String::NewFromUtf8(iso, "url", NewStringType::kNormal)
           .ToLocal(&url_key)) {
    return;
  }
  meta->CreateDataProperty(context, url_key, url_val).FromMaybe(false);

  m_ctx* ctx = recoverModuleContext(context);
  if (ctx == nullptr) {
    return;
  }
  // import.meta.resolve, when the embedder answers it
  // (Context::SetImportMetaResolver): a function bound to this module's URL.
  if (goHasImportMetaResolver(ctx)) {
    Local<Function> resolve;
    Local<String> resolve_key;
    if (Function::New(context, importMetaResolve, url_val, 1,
                      ConstructorBehavior::kThrow)
            .ToLocal(&resolve) &&
        String::NewFromUtf8(iso, "resolve", NewStringType::kNormal)
            .ToLocal(&resolve_key)) {
      resolve->SetName(resolve_key);
      meta->CreateDataProperty(context, resolve_key, resolve).FromMaybe(false);
    }
  }
  // Then the embedder's own initializer (Context::SetImportMetaInitializer),
  // which may add to or replace what is there.
  if (ctx->importMetaInit.IsEmpty()) {
    return;
  }
  Local<Function> init = ctx->importMetaInit.Get(iso);
  Local<Value> args[2] = {meta, url_val};
  // An initializer that throws leaves import.meta as far as it got; the
  // module that touched import.meta must not see the embedder's exception.
  TryCatch try_catch(iso);
  init->Call(context, Undefined(iso), 2, args).IsEmpty();
}

// ContextRegisterModule stores ES module source under a specifier string so
// the dynamic-import host hook can compile it. Registered on the context; the
// hook recovers the same context via the ctx_ref embedder slot.
void ContextRegisterModule(ContextPtr ctx, const char* specifier,
                           const char* source, int source_len) {
  // By length: a module's text may hold U+0000, which a C string would end at.
  ctx->modules[specifier] = std::string(source, source_len);
  // New source under a specifier retires the record compiled from the old
  // source; otherwise a second document would import the previous page's
  // module.
  auto record = ctx->moduleRecords.find(specifier);
  if (record != ctx->moduleRecords.end()) {
    record->second.Reset();
    ctx->moduleRecords.erase(record);
  }
  auto failed = ctx->moduleCompileErrors.find(specifier);
  if (failed != ctx->moduleCompileErrors.end()) {
    failed->second.Reset();
    ctx->moduleCompileErrors.erase(failed);
  }
}

// IsolateWarmupOldGenerationHeap forces V8 to commit ~target_bytes of
// old-generation pages by allocating an Array of distinct one-byte
// strings totaling that size, then dropping the reference and running
// LowMemoryNotification (which performs a full Mark-Compact). With
// --no-memory-reducer set, the freed pages are NOT returned to the OS —
// they remain available for subsequent allocations.
//
// Why distinct strings: V8 deduplicates "X".repeat(N) and similar
// expressions; without distinct content V8 retains a single underlying
// String. We build per-iteration content using a counter so each chunk
// is unique.
//
// The work runs on an internal context attached to the isolate (slot 0
// data), so callers don't need to pass one.
int IsolateWarmupOldGenerationHeap(IsolatePtr iso, size_t target_bytes) {
  if (iso == nullptr || target_bytes == 0) {
    return 0;
  }
  ISOLATE_SCOPE_INTERNAL_CONTEXT(iso);
  Local<Context> local_ctx = ctx->ptr.Get(iso);
  Context::Scope context_scope(local_ctx);
  TryCatch try_catch(iso);

  // Each chunk is 1 MiB of unique bytes; total iterations = target / 1MB.
  // The buffer is built then dropped before the GC, so peak working set
  // is ~target_bytes plus per-string V8 metadata.
  //
  // String construction uses ASCII per-character and Array.from + join
  // to avoid the O(N^2) trap of `s += ...`. Per-iteration content is
  // unique (offset by chunk index) so V8's string deduplication does
  // not collapse the buffer to a single underlying allocation.
  const size_t kChunkBytes = 1u << 20;  // 1 MiB
  size_t chunks = (target_bytes + kChunkBytes - 1) / kChunkBytes;
  std::ostringstream src;
  src << "(function(){var __wbuf__=[];"
      << "var __n__=" << kChunkBytes << ";"
      << "for(var i=0;i<" << chunks << ";i++){"
      << "var arr=new Array(__n__);"
      << "var off=(i*7)&0x7F;"
      << "for(var j=0;j<__n__;j++)arr[j]=String.fromCharCode((j+off)&0x7F);"
      << "__wbuf__.push(arr.join(''));"
      << "}"
      << "__wbuf__=null;"
      << "})();";
  std::string code = src.str();
  Local<String> source;
  if (!String::NewFromUtf8(iso, code.c_str(), NewStringType::kNormal,
                           static_cast<int>(code.size()))
           .ToLocal(&source)) {
    return 1;
  }
  Local<Script> script;
  if (!Script::Compile(local_ctx, source).ToLocal(&script)) {
    return 2;
  }
  Local<Value> result;
  if (!script->Run(local_ctx).ToLocal(&result)) {
    return 3;
  }
  // We deliberately do NOT call LowMemoryNotification here. That call
  // bypasses --no-memory-reducer and decommits the freshly committed
  // pages back to the OS — defeating the entire warmup. By dropping the
  // __wbuf__ reference inside the script and letting V8's normal GC
  // reclaim the strings later, the underlying old-space pages stay in
  // V8's free list ready for the next allocation. With
  // --no-memory-reducer set globally, V8 retains those pages between
  // calls instead of returning them to the OS.
  return 0;
}

IsolateHStatistics IsolationGetHeapStatistics(IsolatePtr iso) {
  if (iso == nullptr) {
    return IsolateHStatistics{0};
  }
  v8::HeapStatistics hs;
  iso->GetHeapStatistics(&hs);

  return IsolateHStatistics{hs.total_heap_size(),
                            hs.total_heap_size_executable(),
                            hs.total_physical_size(),
                            hs.total_available_size(),
                            hs.used_heap_size(),
                            hs.heap_size_limit(),
                            hs.malloced_memory(),
                            hs.external_memory(),
                            hs.peak_malloced_memory(),
                            hs.number_of_native_contexts(),
                            hs.number_of_detached_contexts()};
}

/********** Script streaming **********/

// OneShotSourceStream hands V8 the whole source as one chunk: the embedder
// streams a script it already holds, so that the parse and compile run on a
// background thread rather than on the isolate's. V8 takes ownership of the
// chunk it is given.
class OneShotSourceStream : public ScriptCompiler::ExternalSourceStream {
 public:
  OneShotSourceStream(const char* s, int len)
      : data_(len > 0 ? new uint8_t[len] : nullptr), len_(len > 0 ? len : 0) {
    if (data_) {
      memcpy(data_, s, len_);
    }
  }
  ~OneShotSourceStream() override { delete[] data_; }

  size_t GetMoreData(const uint8_t** src) override {
    if (!data_) {
      *src = nullptr;
      return 0;
    }
    *src = data_;
    size_t n = len_;
    data_ = nullptr;
    len_ = 0;
    return n;
  }

 private:
  uint8_t* data_;
  size_t len_;
};

// QueueSourceStream is a source pushed in chunks as they arrive, from any
// thread, while V8 parses on its background thread: GetMoreData waits for
// the next chunk or the end.
class QueueSourceStream : public ScriptCompiler::ExternalSourceStream {
 public:
  ~QueueSourceStream() override {
    for (auto& chunk : chunks_) {
      delete[] chunk.first;
    }
  }

  void Push(const char* s, int len) {
    if (len <= 0) {
      return;
    }
    uint8_t* copy = new uint8_t[len];
    memcpy(copy, s, len);
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (finished_) {
        delete[] copy;
        return;
      }
      chunks_.emplace_back(copy, static_cast<size_t>(len));
    }
    cv_.notify_one();
  }

  void Finish() {
    {
      std::lock_guard<std::mutex> lock(mu_);
      finished_ = true;
    }
    cv_.notify_one();
  }

  size_t GetMoreData(const uint8_t** src) override {
    std::unique_lock<std::mutex> lock(mu_);
    cv_.wait(lock, [this] { return !chunks_.empty() || finished_; });
    if (chunks_.empty()) {
      *src = nullptr;
      return 0;
    }
    auto chunk = chunks_.front();
    chunks_.pop_front();
    *src = chunk.first;
    return chunk.second;
  }

 private:
  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<std::pair<uint8_t*, size_t>> chunks_;
  bool finished_ = false;
};

struct m_scriptStream {
  std::unique_ptr<ScriptCompiler::StreamedSource> source;
  std::unique_ptr<ScriptCompiler::ScriptStreamingTask> task;
  // The pushed source, when there is one; owned by source.
  QueueSourceStream* queue = nullptr;
};

ScriptStreamPtr IsolateStartIncrementalScriptStream(IsolatePtr iso) {
  ISOLATE_SCOPE(iso);
  m_scriptStream* stream = new m_scriptStream;
  auto queue = std::make_unique<QueueSourceStream>();
  stream->queue = queue.get();
  stream->source.reset(new ScriptCompiler::StreamedSource(
      std::move(queue), ScriptCompiler::StreamedSource::UTF8));
  stream->task.reset(
      ScriptCompiler::StartStreaming(iso, stream->source.get()));
  return stream;
}

void ScriptStreamPush(ScriptStreamPtr stream, const char* s, int s_len) {
  if (stream && stream->queue) {
    stream->queue->Push(s, s_len);
  }
}

void ScriptStreamFinish(ScriptStreamPtr stream) {
  if (stream && stream->queue) {
    stream->queue->Finish();
  }
}

ScriptStreamPtr IsolateStartScriptStream(IsolatePtr iso,
                                         const char* s,
                                         int s_len) {
  ISOLATE_SCOPE(iso);
  m_scriptStream* stream = new m_scriptStream;
  stream->source.reset(new ScriptCompiler::StreamedSource(
      std::make_unique<OneShotSourceStream>(s, s_len),
      ScriptCompiler::StreamedSource::UTF8));
  stream->task.reset(
      ScriptCompiler::StartStreaming(iso, stream->source.get()));
  return stream;
}

void ScriptStreamRun(ScriptStreamPtr stream) {
  if (stream && stream->task) {
    stream->task->Run();
  }
}

RtnUnboundScript ScriptStreamCompile(IsolatePtr iso,
                                     ScriptStreamPtr stream,
                                     const char* s,
                                     int s_len,
                                     const char* o,
                                     int opaque,
                                     int line_offset,
                                     int column_offset) {
  ISOLATE_SCOPE_INTERNAL_CONTEXT(iso);
  TryCatch try_catch(iso);
  Local<Context> local_ctx = ctx->ptr.Get(iso);
  Context::Scope context_scope(local_ctx);

  RtnUnboundScript rtn = {};
  Local<String> src =
      String::NewFromUtf8(iso, s, NewStringType::kNormal, s_len)
          .ToLocalChecked();
  Local<String> ogn =
      String::NewFromUtf8(iso, o, NewStringType::kNormal).ToLocalChecked();
  // As IsolateCompileUnboundScript: an opaque script's errors are muted,
  // and the offsets place the script in its resource.
  ScriptOrigin script_origin(ogn, line_offset, column_offset, false, -1,
                             Local<Value>(), opaque != 0);
  Local<Script> script;
  if (!ScriptCompiler::Compile(local_ctx, stream->source.get(), src,
                               script_origin)
           .ToLocal(&script)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  m_unboundScript* us = new m_unboundScript;
  us->ptr.Reset(iso, script->GetUnboundScript());
  rtn.ptr = tracked_unbound_script(ctx, us);
  return rtn;
}

void ScriptStreamFree(ScriptStreamPtr stream) {
  delete stream;
}

RtnUnboundScript IsolateCompileUnboundScript(IsolatePtr iso,
                                             const char* s,
                                             int s_len,
                                             const char* o,
                                             CompileOptions opts) {
  ISOLATE_SCOPE_INTERNAL_CONTEXT(iso);
  TryCatch try_catch(iso);
  Local<Context> local_ctx = ctx->ptr.Get(iso);
  Context::Scope context_scope(local_ctx);

  RtnUnboundScript rtn = {};

  Local<String> src =
      String::NewFromUtf8(iso, s, NewStringType::kNormal, s_len)
          .ToLocalChecked();
  Local<String> ogn =
      String::NewFromUtf8(iso, o, NewStringType::kNormal).ToLocalChecked();

  ScriptCompiler::CompileOptions option =
      static_cast<ScriptCompiler::CompileOptions>(opts.compileOption);

  ScriptCompiler::CachedData* cached_data = nullptr;

  if (opts.cachedData.data) {
    cached_data = new ScriptCompiler::CachedData(opts.cachedData.data,
                                                 opts.cachedData.length);
  }

  // An opaque script is one the embedder fetched from another origin without
  // CORS: the message of anything it throws says so (Message::IsOpaque), and
  // the embedder mutes what it reports. Not shared cross-origin either, as
  // Blink compiles such a script.
  ScriptOrigin script_origin(ogn, opts.lineOffset, opts.columnOffset, false,
                             -1, Local<Value>(), opts.opaque != 0);

  ScriptCompiler::Source source(src, script_origin, cached_data);

  Local<UnboundScript> unbound_script;
  if (!ScriptCompiler::CompileUnboundScript(iso, &source, option)
           .ToLocal(&unbound_script)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  };

  if (cached_data) {
    rtn.cachedDataRejected = cached_data->rejected;
  }

  m_unboundScript* us = new m_unboundScript;
  us->ptr.Reset(iso, unbound_script);
  rtn.ptr = tracked_unbound_script(ctx, us);
  return rtn;
}

// v8::debug::CompileInspectorScript, from V8's debug interface
// (src/debug/debug-interface.h, not a public header): it compiles a script of
// type Script::Type::kInspector, which -- like an extension's -- is not user
// JavaScript to V8. Its functions print as native code and its frames stay out
// of stack traces, and unlike an extension's it is an ordinary script in every
// other way: compiled when asked, run in any context, kept by a startup
// snapshot. Declared with C++ linkage: this part of the file is extern "C".
extern "C++" {
namespace v8 {
namespace debug {
MaybeLocal<UnboundScript> CompileInspectorScript(Isolate* isolate,
                                                 Local<String> source);
}  // namespace debug
}  // namespace v8
}

RtnUnboundScript IsolateCompileBuiltinScript(IsolatePtr iso,
                                             const char* s,
                                             int s_len) {
  ISOLATE_SCOPE_INTERNAL_CONTEXT(iso);
  TryCatch try_catch(iso);
  Local<Context> local_ctx = ctx->ptr.Get(iso);
  Context::Scope context_scope(local_ctx);

  RtnUnboundScript rtn = {};
  Local<String> src;
  if (!String::NewFromUtf8(iso, s, NewStringType::kNormal, s_len)
           .ToLocal(&src)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  Local<UnboundScript> unbound_script;
  if (!debug::CompileInspectorScript(iso, src).ToLocal(&unbound_script)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  m_unboundScript* us = new m_unboundScript;
  us->ptr.Reset(iso, unbound_script);
  rtn.ptr = tracked_unbound_script(ctx, us);
  return rtn;
}

// IsolateCheckModuleSyntax parses s as a module and keeps nothing: what an
// embedder that fetches a module graph itself needs to know before it fetches
// a module's imports, since a module that does not parse has none.
RtnError IsolateCheckModuleSyntax(IsolatePtr iso,
                                  const char* s,
                                  int s_len,
                                  const char* o) {
  ISOLATE_SCOPE_INTERNAL_CONTEXT(iso);
  TryCatch try_catch(iso);
  Local<Context> local_ctx = ctx->ptr.Get(iso);
  Context::Scope context_scope(local_ctx);

  RtnError rtn = {nullptr, nullptr, nullptr};
  Local<String> src;
  Local<String> ogn;
  if (!String::NewFromUtf8(iso, s, NewStringType::kNormal, s_len)
           .ToLocal(&src) ||
      !String::NewFromUtf8(iso, o, NewStringType::kNormal).ToLocal(&ogn)) {
    return rtn;
  }
  ScriptOrigin origin(ogn, 0, 0, false, -1, Local<Value>(), false, false,
                      true);
  ScriptCompiler::Source source(src, origin);
  Local<Module> module;
  if (!ScriptCompiler::CompileModule(iso, &source).ToLocal(&module)) {
    rtn = ExceptionError(try_catch, iso, local_ctx);
  }
  return rtn;
}

/********** Exceptions & Errors **********/

ValuePtr IsolateThrowException(IsolatePtr iso, ValuePtr value) {
  ISOLATE_SCOPE(iso);
  m_ctx* ctx = value->ctx;

  Local<Value> throw_ret_val = iso->ThrowException(value->ptr.Get(iso));

  m_value* new_val = new m_value;
  new_val->id = 0;
  new_val->iso = iso;
  new_val->ctx = ctx;
  new_val->ptr =
      Global<Value>(iso, throw_ret_val);

  return tracked_value(ctx, new_val);
}

/********** CpuProfiler **********/

CPUProfiler* NewCPUProfiler(IsolatePtr iso_ptr) {
  Isolate* iso = static_cast<Isolate*>(iso_ptr);
  Locker locker(iso);
  Isolate::Scope isolate_scope(iso);
  HandleScope handle_scope(iso);

  CPUProfiler* c = new CPUProfiler;
  c->iso = iso;
  c->ptr = CpuProfiler::New(iso);
  return c;
}

void CPUProfilerDispose(CPUProfiler* profiler) {
  if (profiler->ptr == nullptr) {
    return;
  }
  profiler->ptr->Dispose();

  delete profiler;
}

void CPUProfilerStartProfiling(CPUProfiler* profiler, const char* title) {
  if (profiler->iso == nullptr) {
    return;
  }

  Locker locker(profiler->iso);
  Isolate::Scope isolate_scope(profiler->iso);
  HandleScope handle_scope(profiler->iso);

  Local<String> title_str =
      String::NewFromUtf8(profiler->iso, title, NewStringType::kNormal)
          .ToLocalChecked();
  profiler->ptr->StartProfiling(title_str);
}

CPUProfileNode* NewCPUProfileNode(const CpuProfileNode* ptr_) {
  int count = ptr_->GetChildrenCount();
  CPUProfileNode** children = new CPUProfileNode*[count];
  for (int i = 0; i < count; ++i) {
    children[i] = NewCPUProfileNode(ptr_->GetChild(i));
  }

  CPUProfileNode* root = new CPUProfileNode{
      ptr_,
      ptr_->GetNodeId(),
      ptr_->GetScriptId(),
      ptr_->GetScriptResourceNameStr(),
      ptr_->GetFunctionNameStr(),
      ptr_->GetLineNumber(),
      ptr_->GetColumnNumber(),
      ptr_->GetHitCount(),
      ptr_->GetBailoutReason(),
      count,
      children,
  };
  return root;
}

CPUProfile* CPUProfilerStopProfiling(CPUProfiler* profiler, const char* title) {
  if (profiler->iso == nullptr) {
    return nullptr;
  }

  Locker locker(profiler->iso);
  Isolate::Scope isolate_scope(profiler->iso);
  HandleScope handle_scope(profiler->iso);

  Local<String> title_str =
      String::NewFromUtf8(profiler->iso, title, NewStringType::kNormal)
          .ToLocalChecked();

  CPUProfile* profile = new CPUProfile;
  profile->ptr = profiler->ptr->StopProfiling(title_str);

  Local<String> str = profile->ptr->GetTitle();
  String::Utf8Value t(profiler->iso, str);
  profile->title = CopyString(t);

  CPUProfileNode* root = NewCPUProfileNode(profile->ptr->GetTopDownRoot());
  profile->root = root;

  profile->startTime = profile->ptr->GetStartTime();
  profile->endTime = profile->ptr->GetEndTime();

  return profile;
}

void CPUProfileNodeDelete(CPUProfileNode* node) {
  for (int i = 0; i < node->childrenCount; ++i) {
    CPUProfileNodeDelete(node->children[i]);
  }

  delete[] node->children;
  delete node;
}

void CPUProfileDelete(CPUProfile* profile) {
  if (profile->ptr == nullptr) {
    return;
  }
  profile->ptr->Delete();
  free((void*)profile->title);

  CPUProfileNodeDelete(profile->root);

  delete profile;
}

/********** Template **********/

#define LOCAL_TEMPLATE(tmpl_ptr)     \
  Isolate* iso = tmpl_ptr->iso;      \
  Locker locker(iso);                \
  Isolate::Scope isolate_scope(iso); \
  HandleScope handle_scope(iso);     \
  Local<Template> tmpl = tmpl_ptr->ptr->Get(iso);

void TemplateFreeWrapper(TemplatePtr tmpl) {
  // Intentionally leak the heap-allocated Persistent<Template>. Go's GC may
  // invoke this finalizer after the owning Isolate is already disposed (at
  // program exit, for instance), in which case Reset()ing would trip V8's
  // node->IsInUse() DCHECK. The handle slot is reclaimed when the isolate is
  // destroyed; the memory cost is negligible for templates' typical lifetime.
  delete tmpl;
}

void TemplateRelease(TemplatePtr ptr) {
  if (!ptr) return;
  {
    Isolate* iso = ptr->iso;
    Locker locker(iso);
    Isolate::Scope isolate_scope(iso);
    ptr->ptr->Reset();
  }
  delete ptr->ptr;
  delete ptr;
}

void TemplateSetValue(TemplatePtr ptr,
                      const char* name,
                      ValuePtr val,
                      int attributes) {
  LOCAL_TEMPLATE(ptr);

  Local<String> prop_name =
      String::NewFromUtf8(iso, name, NewStringType::kNormal).ToLocalChecked();
  tmpl->Set(prop_name, val->ptr.Get(iso), (PropertyAttribute)attributes);
}

// A property keyed by the v8::Private named name (Private::ForApi, the one
// Object.SetPrivate and Context.PrivateSymbol name) on every instance the
// template makes: a brand script cannot see, copied in with the instance
// rather than written after it by a second crossing.
void TemplateSetPrivate(TemplatePtr ptr,
                        const char* name,
                        ValuePtr val,
                        int attributes) {
  LOCAL_TEMPLATE(ptr);

  Local<String> prop_name =
      String::NewFromUtf8(iso, name, NewStringType::kNormal).ToLocalChecked();
  tmpl->SetPrivate(Private::ForApi(iso, prop_name), val->ptr.Get(iso),
                   (PropertyAttribute)attributes);
}

void TemplateSetTemplate(TemplatePtr ptr,
                         const char* name,
                         TemplatePtr obj,
                         int attributes) {
  LOCAL_TEMPLATE(ptr);

  Local<String> prop_name =
      String::NewFromUtf8(iso, name, NewStringType::kNormal).ToLocalChecked();
  tmpl->Set(prop_name, obj->ptr->Get(iso), (PropertyAttribute)attributes);
}

/********** ObjectTemplate **********/

TemplatePtr NewObjectTemplate(IsolatePtr iso) {
  Locker locker(iso);
  Isolate::Scope isolate_scope(iso);
  HandleScope handle_scope(iso);

  m_template* ot = new m_template;
  ot->iso = iso;
  ot->ptr = new Persistent<Template>(iso, ObjectTemplate::New(iso));
  return ot;
}

RtnValue ObjectTemplateNewInstance(TemplatePtr ptr, ContextPtr ctx) {
  LOCAL_TEMPLATE(ptr);
  ContextUse ctx_use(ctx);
  TryCatch try_catch(iso);
  Local<Context> local_ctx = ctx->ptr.Get(iso);
  Context::Scope context_scope(local_ctx);

  RtnValue rtn = {};

  Local<ObjectTemplate> obj_tmpl = tmpl.As<ObjectTemplate>();
  Local<Object> obj;
  if (!obj_tmpl->NewInstance(local_ctx).ToLocal(&obj)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }

  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(iso, obj);
  rtn.value = tracked_value(ctx, val);
  return rtn;
}

void ObjectTemplateSetInternalFieldCount(TemplatePtr ptr, int field_count) {
  LOCAL_TEMPLATE(ptr);

  Local<ObjectTemplate> obj_tmpl = tmpl.As<ObjectTemplate>();
  obj_tmpl->SetInternalFieldCount(field_count);
}

int ObjectTemplateInternalFieldCount(TemplatePtr ptr) {
  LOCAL_TEMPLATE(ptr);

  Local<ObjectTemplate> obj_tmpl = tmpl.As<ObjectTemplate>();
  return obj_tmpl->InternalFieldCount();
}

static void FunctionTemplateCallback(const FunctionCallbackInfo<Value>& info);
static void CallAsFunctionTemplateCallback(
    const FunctionCallbackInfo<Value>& info);

void ObjectTemplateSetCodeLike(TemplatePtr ptr) {
  LOCAL_TEMPLATE(ptr);

  Local<ObjectTemplate> obj_tmpl = tmpl.As<ObjectTemplate>();
  obj_tmpl->SetCodeLike();
}

void ObjectTemplateMarkAsUndetectable(TemplatePtr ptr) {
  LOCAL_TEMPLATE(ptr);

  Local<ObjectTemplate> obj_tmpl = tmpl.As<ObjectTemplate>();
  obj_tmpl->MarkAsUndetectable();
}

void ObjectTemplateSetCallAsFunctionHandler(TemplatePtr ptr, int callback_ref) {
  LOCAL_TEMPLATE(ptr);

  Local<Integer> cbData = Integer::New(iso, callback_ref);
  Local<ObjectTemplate> obj_tmpl = tmpl.As<ObjectTemplate>();
  obj_tmpl->SetCallAsFunctionHandler(CallAsFunctionTemplateCallback, cbData);
}

/********** FunctionTemplate **********/

// kNoInternalField must match noInternalField in function_template.go: the
// value that says "the receiver's internal field 0 is not a 32-bit integer",
// chosen outside the int32 range so no real field value collides with it.
static const int64_t kNoInternalField = -(int64_t(1) << 40);

// kNoCallback is the callback reference that means "none". Not -1: a
// negative reference is a callback table's (snapshot.go), and -1 is its
// first entry. Must match noCallback in snapshot.go.
static const int kNoCallback = std::numeric_limits<int>::min();

// tableContextRef is the context whose callback table a table reference
// (a negative one, snapshot.go) is looked up in: the realm the callback
// belongs to. For a function that is the current context, which V8 enters
// before it calls an API function; an interceptor or a call-as-function
// handler runs in the realm of whoever reached it, so there it is the
// creation context of the object it is on. ctx_ref when that cannot be told.
static int tableContextRef(Isolate* iso, Local<Value> holder, int ctx_ref) {
  if (holder.IsEmpty() || !holder->IsObject()) {
    return ctx_ref;
  }
  Local<Context> creation;
  if (!holder.As<Object>()->GetCreationContext(iso).ToLocal(&creation)) {
    return ctx_ref;
  }
  Local<Value> ref_val = creation->GetEmbedderData(1);
  if (ref_val.IsEmpty() || !ref_val->IsInt32()) {
    return ctx_ref;
  }
  return ref_val.As<Integer>()->Value();
}

static void functionCallback(const FunctionCallbackInfo<Value>& info,
                             bool receiverRealm);

static void FunctionTemplateCallback(const FunctionCallbackInfo<Value>& info) {
  functionCallback(info, false);
}

// CallAsFunctionTemplateCallback is FunctionTemplateCallback for an object
// made callable (ObjectTemplateSetCallAsFunctionHandler): V8 does not enter
// the object's realm to call it, so a table reference is resolved in the
// receiver's.
static void CallAsFunctionTemplateCallback(
    const FunctionCallbackInfo<Value>& info) {
  functionCallback(info, true);
}

static void functionCallback(const FunctionCallbackInfo<Value>& info,
                             bool receiverRealm) {
  Isolate* iso = info.GetIsolate();
  ISOLATE_SCOPE(iso);

  // This callback function can be called from any Context, which we only know
  // at runtime. We extract the Context reference from the embedder data so that
  // we can use the context registry to match the Context on the Go side
  Local<Context> local_ctx = iso->GetCurrentContext();
  if (local_ctx.IsEmpty()) {
    return;
  }
  Local<Value> ref_val = local_ctx->GetEmbedderData(1);
  if (ref_val.IsEmpty() || !ref_val->IsInt32()) {
    return;
  }
  int ctx_ref = ref_val.As<Integer>()->Value();
  m_ctx* ctx = contextOf(iso, ctx_ref);
  if (ctx == nullptr) {
    // The context that owns this function has been closed while something
    // still held the function: a document that has gone away, called from one
    // that has not. V8 enters an API function's OWN creation context before
    // invoking it, so this fires whenever a page keeps a callable — or an
    // object with methods on it — belonging to an iframe it then navigates.
    //
    // goContext answers null for exactly that and says so in its comment, but
    // nothing here checked: tracked_value writes through ctx to
    // ctx->nextValId, sixteen decimal bytes past a null pointer, and the
    // process dies inside cgo where no Go recover can reach it. Five lines of
    // page script were enough —
    //
    //   const d = frame.contentDocument;
    //   frame.onload = () => d.createElement("div");
    //   frame.src = "...";
    //
    // Answering undefined is what the embedder's own guard for this
    // (js.Runtime.gone) already answers when the call gets as far as Go.
    return;
  }
  ContextUse ctx_use(ctx);

  int callback_ref = info.Data().As<Integer>()->Value();

  // Watermark for the return-value release below: any internal-context value
  // id above this was minted by the callback we are about to run.
  m_ctx* internal_ctx = isolateInternalContext(iso);
  long internal_val_watermark = internal_ctx ? internal_ctx->nextValId : 0;

  int args_count = info.Length();
  ValuePtr thisAndArgs[args_count + 1];
  ValueNote notes[args_count + 1];
  CallValues values(iso, ctx, thisAndArgs, notes);
  values.add(info.This());
  for (int i = 0; i < args_count; i++) {
    values.add(info[i]);
  }

  // The receiver's internal field 0, read here rather than fetched back: see
  // FunctionCallbackInfo.ThisInternalField. Anything that is not a 32-bit
  // integer — no internal fields at all, an unset field, an embedder storing
  // something else there — reports the sentinel and the Go side falls back to
  // the general path.
  int64_t this_field0 = kNoInternalField;
  if (notes[0].kind & NoteField) {
    this_field0 = notes[0].num;
  }

  int table_ref = ctx_ref;
  if (receiverRealm && callback_ref < 0 && callback_ref != kNoCallback) {
    table_ref = tableContextRef(iso, info.This(), ctx_ref);
  }
  ValuePtr val =
      goFunctionCallbackIn(ctx_ref, table_ref, callback_ref, thisAndArgs, notes,
                           args_count, this_field0, &values.release);
  if (val != nullptr) {
    info.GetReturnValue().Set(val->ptr.Get(iso));

    // Release a return value this call created. Once Set() copies its Local
    // into V8's return slot, V8 roots the underlying value for as long as JS
    // needs it; our m_value wrapper (and the strong Global<Value> it holds)
    // is dead weight from here on. Go callbacks build return values with
    // NewValue(iso, ...), which tracks them in the *isolate's internal*
    // context (iso->GetData(0)->vals) — freed only at IsolateDispose, never
    // at the per-call Context::Close. There is no finalizer on the Go *Value
    // either, so without this drop every callback return value leaks a
    // strongly-reachable pin for the isolate's whole lifetime. A JS Proxy
    // that calls a host function on every property access (see the deskbot
    // msgbridge) turns that into unbounded, un-GC-able heap growth and a
    // "last resort GC frees 0 bytes" CALL_AND_RETRY_LAST OOM.
    //
    // Only values this call minted may be dropped. A returned value the Go
    // side still holds a handle to must survive, and there are three kinds:
    //
    //   - Null(iso) / Undefined(iso), which are per-isolate singletons cached
    //     on the Go *Isolate and returned by callbacks constantly. Freeing one
    //     turns every later Null(iso) into a use-after-free.
    //   - values tracked in a real Context rather than the internal one —
    //     ObjectTemplate instances, RunScript results, callback args. Those
    //     belong to the context and are freed at its Close.
    //   - anything created before this call and cached on the Go side, such as
    //     a DOM binding's per-node wrapper object returned on every access.
    //
    // The watermark taken before the callback ran separates them: an internal
    // context id above it can only have come from a NewValue(iso, ...) inside
    // this call, which is exactly the leak the drop exists to prevent.
    bool mintedByThisCall = internal_ctx != nullptr && val->ctx == internal_ctx &&
                            val->id > internal_val_watermark;

    // `this` and the args are context-tracked, so mintedByThisCall already
    // excludes them; the identity check is belt and braces against a future
    // change to how they are tracked, where a double-free would be the cost.
    bool aliasesThisOrArg = false;
    for (int i = 0; i <= args_count; i++) {
      if (thisAndArgs[i] == val) {
        aliasesThisOrArg = true;
        break;
      }
    }
    if (mintedByThisCall && !aliasesThisOrArg) {
      if (val->id != 0 && val->ctx != nullptr) {
        val->ctx->vals.remove(val);
      }
      val->ptr.Reset();
      delete val;
    }
  } else {
    info.GetReturnValue().SetUndefined();
  }
}

TemplatePtr NewFunctionTemplate(IsolatePtr iso, int callback_ref) {
  Locker locker(iso);
  Isolate::Scope isolate_scope(iso);
  HandleScope handle_scope(iso);

  // (rogchap) We only need to store one value, callback_ref, into the
  // C++ callback function data, but if we needed to store more items we could
  // use an V8::Array; this would require the internal context from
  // iso->GetData(0)
  Local<Integer> cbData = Integer::New(iso, callback_ref);

  m_template* ot = new m_template;
  ot->iso = iso;
  ot->ptr = new Persistent<Template>(
      iso, FunctionTemplate::New(iso, FunctionTemplateCallback, cbData));
  return ot;
}

RtnValue FunctionTemplateGetFunction(TemplatePtr ptr, ContextPtr ctx) {
  LOCAL_TEMPLATE(ptr);
  ContextUse ctx_use(ctx);
  TryCatch try_catch(iso);
  Local<Context> local_ctx = ctx->ptr.Get(iso);
  Context::Scope context_scope(local_ctx);

  Local<FunctionTemplate> fn_tmpl = tmpl.As<FunctionTemplate>();
  RtnValue rtn = {};
  Local<Function> fn;
  if (!fn_tmpl->GetFunction(local_ctx).ToLocal(&fn)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }

  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(iso, fn);
  rtn.value = tracked_value(ctx, val);
  return rtn;
}

void FunctionTemplatePrototypeSetValue(TemplatePtr ptr,
                                       const char* name,
                                       ValuePtr val,
                                       int attributes) {
  LOCAL_TEMPLATE(ptr);

  Local<FunctionTemplate> fn_tmpl = tmpl.As<FunctionTemplate>();
  Local<ObjectTemplate> proto = fn_tmpl->PrototypeTemplate();
  Local<String> prop_name =
      String::NewFromUtf8(iso, name, NewStringType::kNormal).ToLocalChecked();
  proto->Set(prop_name, val->ptr.Get(iso), (PropertyAttribute)attributes);
}

TemplatePtr FunctionTemplatePrototypeSetMethod(TemplatePtr ptr,
                                               const char* name,
                                               int callback_ref) {
  LOCAL_TEMPLATE(ptr);

  Local<FunctionTemplate> parent = tmpl.As<FunctionTemplate>();
  Local<ObjectTemplate> proto = parent->PrototypeTemplate();
  Local<String> prop_name =
      String::NewFromUtf8(iso, name, NewStringType::kNormal).ToLocalChecked();

  Local<Integer> cbData = Integer::New(iso, callback_ref);
  Local<FunctionTemplate> child =
      FunctionTemplate::New(iso, FunctionTemplateCallback, cbData);
  proto->Set(prop_name, child);

  m_template* ot = new m_template;
  ot->iso = iso;
  ot->ptr = new Persistent<Template>(iso, child);
  return ot;
}

/********** Fast callbacks **********/

static void weakValueCallback(const WeakCallbackInfo<m_value>& info);
static void weakValueReleasingCallback(const WeakCallbackInfo<m_value>& info);
static void weakTokenCallback(const WeakCallbackInfo<m_value>& info);

// The template's data is one Number: the callback reference times 2^16 plus
// the spec, two bits an argument ('v' = 1, 's' = 2), so a call reads both
// with one load. A double holds a reference up to 2^37, and a reference is a
// per-isolate counter of templates made.
static const double kFastSpecRadix = 65536.0;

static int fastSpecBits(const char* spec) {
  int bits = 0;
  for (int i = 0; spec != nullptr && spec[i] != 0 && i < kFastMaxArgs; i++) {
    int code = spec[i] == 's' ? 2 : 1;
    bits |= code << (2 * i);
  }
  return bits;
}

// oneByteInto: see ValueToString.
static inline int oneByteInto(Isolate* iso,
                              Local<String> str,
                              char* buf,
                              int cap);

// FastArgBytes holds a string argument's bytes for the call: in place while
// they are few, as a name or an id is.
struct FastArgBytes {
  char near[120];
  char* far = nullptr;
  char* room(size_t n) {
    if (n <= sizeof(near)) {
      return near;
    }
    far = static_cast<char*>(malloc(n));
    return far;
  }
  ~FastArgBytes() {
    if (far != nullptr) {
      free(far);
    }
  }
};

// fastDecode fills |out| for one argument. |storage| owns a string's bytes
// for the rest of the call. False means a conversion threw: the exception is
// pending and the call must return without running the binding.
static bool fastDecode(Isolate* iso,
                       Local<Context> local_ctx,
                       Local<Value> v,
                       int code,
                       FastArg* out,
                       FastArgBytes* storage) {
  out->i32 = 0;
  out->f64 = 0;
  out->str = nullptr;
  out->len = 0;
  if (v->IsUndefined()) {
    out->kind = FastUndefined;
  } else if (v->IsNull()) {
    out->kind = FastNull;
  } else if (v->IsBoolean()) {
    out->kind = FastBool;
    out->i32 = v->IsTrue() ? 1 : 0;
  } else if (v->IsInt32()) {
    out->kind = FastInt32;
    out->i32 = v.As<Int32>()->Value();
    out->f64 = out->i32;
  } else if (v->IsNumber()) {
    out->kind = FastNumber;
    out->f64 = v.As<Number>()->Value();
  } else if (v->IsString()) {
    out->kind = FastString;
  } else if (v->IsObject()) {
    out->kind = FastObject;
    Local<Object> obj = v.As<Object>();
    if (obj->InternalFieldCount() > 0) {
      Local<Data> field = obj->GetInternalField(0);
      if (!field.IsEmpty() && field->IsValue() &&
          field.As<Value>()->IsInt32()) {
        out->kind = FastWrapper;
        out->i32 = field.As<Value>().As<Int32>()->Value();
      }
    }
  } else {
    out->kind = FastOther;
  }
  Local<String> str;
  if (out->kind == FastString) {
    str = v.As<String>();
  } else if (code == 2) {
    if (!v->ToString(local_ctx).ToLocal(&str)) {
      return false;
    }
  } else {
    return true;
  }
  int one = oneByteInto(iso, str, storage->near, sizeof(storage->near));
  if (one >= 0) {
    out->str = storage->near;
    out->len = one;
    return true;
  }
  size_t len = str->Utf8LengthV2(iso);
  char* data = storage->room(len);
  str->WriteUtf8V2(iso, data, len);
  out->str = data;
  out->len = static_cast<int>(len);
  return true;
}

// The buffer a string result is written into, one per thread that runs a
// fast callback. 64 KiB: a longer result comes back as a minted value
// instead.
//
// It is freed with its thread. A bare thread_local pointer was not, and Go
// retires an OS thread whenever a goroutine exits while locked to it, so an
// embedder whose JavaScript runs on a goroutine that moves between threads
// leaks one buffer per thread it ever ran on: a YouTube tab lost 121 MiB of
// malloc this way, 1,935 buffers, in two minutes. A cgo thread ends through
// pthread, so thread-exit destructors run (runtime.mexit returns to the
// thread's C entry when the thread has an OS stack).
static const int kFastRetBufSize = 64 * 1024;
static std::atomic<int> fastRetBufsLive{0};
namespace {
struct FastRetBuffer {
  char* bytes = nullptr;
  char* get() {
    if (bytes == nullptr) {
      bytes = static_cast<char*>(malloc(kFastRetBufSize));
      fastRetBufsLive.fetch_add(1, std::memory_order_relaxed);
    }
    return bytes;
  }
  ~FastRetBuffer() {
    if (bytes != nullptr) {
      free(bytes);
      fastRetBufsLive.fetch_sub(1, std::memory_order_relaxed);
    }
  }
};
}  // namespace
static thread_local FastRetBuffer fastRetBuf;

int FastRetBuffersLive() {
  return fastRetBufsLive.load(std::memory_order_relaxed);
}

static void FastFunctionTemplateCallback(
    const FunctionCallbackInfo<Value>& info) {
  Isolate* iso = info.GetIsolate();
  HandleScope handle_scope(iso);
  Local<Context> local_ctx = iso->GetCurrentContext();
  if (local_ctx.IsEmpty()) {
    return;
  }
  Local<Value> ref_val = local_ctx->GetEmbedderData(1);
  if (ref_val.IsEmpty() || !ref_val->IsInt32()) {
    return;
  }
  int ctx_ref = ref_val.As<Integer>()->Value();

  double data = info.Data().As<Number>()->Value();
  // A negative reference (a callback table's, see snapshot.go) is encoded
  // as the negated whole, so the spec bits survive the sign.
  bool table = data < 0;
  double whole = table ? -data : data;
  int callback_ref = static_cast<int>(whole / kFastSpecRadix);
  int spec = static_cast<int>(whole - callback_ref * kFastSpecRadix);
  if (table) {
    callback_ref = -callback_ref;
  }

  int64_t this_field0 = kNoInternalField;
  {
    Local<Object> self = info.This();
    if (self->InternalFieldCount() > 0) {
      Local<Data> field = self->GetInternalField(0);
      if (!field.IsEmpty() && field->IsValue()) {
        Local<Value> value = field.As<Value>();
        if (value->IsInt32()) {
          this_field0 = value.As<Int32>()->Value();
        }
      }
    }
  }

  int args_count = info.Length();
  FastArg args[kFastMaxArgs];
  FastArgBytes storage[kFastMaxArgs];
  for (int i = 0; i < kFastMaxArgs; i++) {
    int code = (spec >> (2 * i)) & 3;
    if (code == 0) {
      break;
    }
    if (i >= args_count) {
      args[i].kind = FastAbsent;
      args[i].i32 = 0;
      args[i].f64 = 0;
      args[i].str = nullptr;
      args[i].len = 0;
      continue;
    }
    if (!fastDecode(iso, local_ctx, info[i], code, &args[i], &storage[i])) {
      return;
    }
  }

  FastRet ret = {};
  ret.kind = FastRetUndefined;
  ret.buf = fastRetBuf.get();
  ret.cap = kFastRetBufSize;

  goFastCallback(ctx_ref, callback_ref, this_field0, args_count, args, &ret);

  ReturnValue<Value> rv = info.GetReturnValue();
  switch (ret.kind) {
    case FastRetNull:
      rv.SetNull();
      break;
    case FastRetBool:
      rv.Set(ret.i32 != 0);
      break;
    case FastRetInt32:
      rv.Set(ret.i32);
      break;
    case FastRetNumber:
      rv.Set(ret.f64);
      break;
    case FastRetString: {
      Local<String> str;
      // ASCII, which nearly every name and value is, needs no decoding.
      unsigned char high = 0;
      for (int i = 0; i < ret.len; i++) {
        high |= static_cast<unsigned char>(ret.buf[i]);
      }
      if ((high < 0x80
               ? String::NewFromOneByte(
                     iso, reinterpret_cast<const uint8_t*>(ret.buf),
                     NewStringType::kNormal, ret.len)
               : String::NewFromUtf8(iso, ret.buf, NewStringType::kNormal,
                                     ret.len))
              .ToLocal(&str)) {
        rv.Set(str);
      }
      break;
    }
    case FastRetValue:
      if (ret.value != nullptr) {
        rv.Set(ret.value->ptr.Get(iso));
      }
      break;
    case FastRetOwnedValue:
      if (ret.value != nullptr) {
        m_value* val = ret.value;
        rv.Set(val->ptr.Get(iso));
        if (val->id != 0 && val->ctx != nullptr) {
          val->ctx->vals.remove(val);
        }
        val->ptr.Reset();
        delete val;
      }
      break;
    default:
      rv.SetUndefined();
  }
}

TemplatePtr NewFastFunctionTemplate(IsolatePtr iso,
                                    int callback_ref,
                                    const char* spec) {
  Locker locker(iso);
  Isolate::Scope isolate_scope(iso);
  HandleScope handle_scope(iso);

  double whole = (callback_ref < 0 ? -callback_ref : callback_ref) *
                     kFastSpecRadix +
                 fastSpecBits(spec);
  Local<Number> cbData = Number::New(iso, callback_ref < 0 ? -whole : whole);
  m_template* ot = new m_template;
  ot->iso = iso;
  ot->ptr = new Persistent<Template>(
      iso, FunctionTemplate::New(iso, FastFunctionTemplateCallback, cbData));
  return ot;
}

RtnValue ObjectTemplateNewWrapper(TemplatePtr ptr,
                                  ContextPtr ctx,
                                  int32_t field,
                                  ValuePtr proto,
                                  int n,
                                  ValuePtr* keys,
                                  ValuePtr* vals,
                                  int64_t weak_token) {
  LOCAL_TEMPLATE(ptr);
  ContextUse ctx_use(ctx);
  TryCatch try_catch(iso);
  Local<Context> local_ctx = ctx->ptr.Get(iso);
  Context::Scope context_scope(local_ctx);

  RtnValue rtn = {};
  Local<ObjectTemplate> obj_tmpl = tmpl.As<ObjectTemplate>();
  Local<Object> obj;
  if (!obj_tmpl->NewInstance(local_ctx).ToLocal(&obj)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  if (obj->InternalFieldCount() > 0) {
    obj->SetInternalField(0, Integer::New(iso, field));
  }
  if (proto != nullptr) {
    Local<Value> p = proto->ptr.Get(iso);
    if (!obj->SetPrototype(local_ctx, p).FromMaybe(false)) {
      rtn.error = ExceptionError(try_catch, iso, local_ctx);
      return rtn;
    }
  }
  for (int i = 0; i < n; i++) {
    if (keys[i] == nullptr || vals[i] == nullptr) {
      continue;
    }
    if (obj->Set(local_ctx, keys[i]->ptr.Get(iso), vals[i]->ptr.Get(iso))
            .IsNothing()) {
      rtn.error = ExceptionError(try_catch, iso, local_ctx);
      return rtn;
    }
  }

  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(iso, obj);
  rtn.value = tracked_value(ctx, val);
  if (weak_token != 0) {
    val->weak_token = weak_token;
    val->ptr.SetWeak(val, weakTokenCallback, WeakCallbackType::kParameter);
  }
  return rtn;
}

// cloneWrapper is ObjectCloneWrapper inside a scope already entered: the copy
// and its tracked handle, or an empty one for a stamp that is no object.
static Local<Object> cloneWrapper(m_ctx* ctx,
                                  m_value* stamp,
                                  int32_t field,
                                  int64_t weak_token,
                                  ValuePtr* handle) {
  Isolate* iso = ctx->iso;
  Local<Value> from = stamp->ptr.Get(iso);
  if (from.IsEmpty() || !from->IsObject()) {
    return Local<Object>();
  }
  // A copy of the object's body under the same hidden class: no template
  // instantiation and no prototype transition to find, which is most of
  // what a wrapper cost.
  Local<Object> obj = from.As<Object>()->Clone(iso);
  if (obj->InternalFieldCount() > 0) {
    obj->SetInternalField(0, Integer::New(iso, field));
  }

  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(iso, obj);
  *handle = tracked_value(ctx, val);
  if (weak_token != 0) {
    val->weak_token = weak_token;
    val->ptr.SetWeak(val, weakTokenCallback, WeakCallbackType::kParameter);
  }
  return obj;
}

RtnValue ObjectCloneWrapper(ValuePtr stamp,
                            ContextPtr ctx,
                            int32_t field,
                            int64_t weak_token) {
  Isolate* iso = ctx->iso;
  Locker locker(iso);
  Isolate::Scope isolate_scope(iso);
  HandleScope handle_scope(iso);
  ContextUse ctx_use(ctx);

  RtnValue rtn = {};
  cloneWrapper(ctx, stamp, field, weak_token, &rtn.value);
  return rtn;
}

RtnValue NewArrayOfWrappers(ContextPtr ctx, int n, WrapperItem* items) {
  Isolate* iso = ctx->iso;
  Locker locker(iso);
  Isolate::Scope isolate_scope(iso);
  ContextUse ctx_use(ctx);
  // One scope for them all: a wrapper born weak is kept by its handle here
  // until the array has it.
  HandleScope handle_scope(iso);
  Local<Context> local_ctx = ctx->ptr.Get(iso);
  Context::Scope context_scope(local_ctx);
  std::vector<Local<Value>> elements(n);
  // The ones there already first: a weak one of them has nothing else to
  // keep it while the copies are made.
  for (int i = 0; i < n; i++) {
    if (items[i].stamp == nullptr && items[i].value != nullptr) {
      elements[i] = items[i].value->ptr.Get(iso);
    }
  }
  for (int i = 0; i < n; i++) {
    WrapperItem& item = items[i];
    if (item.stamp != nullptr) {
      elements[i] = cloneWrapper(ctx, item.stamp, item.field, item.weak_token,
                                 &item.value);
    } else if (item.value == nullptr && item.same >= 0 && item.same < i) {
      elements[i] = elements[item.same];
    }
    if (elements[i].IsEmpty()) {
      elements[i] = Undefined(iso);
    }
  }
  RtnValue rtn = {};
  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(iso, Array::New(iso, elements.data(), n));
  rtn.value = tracked_value(ctx, val);
  return rtn;
}

RtnValue NewArrayOfValues(ContextPtr ctx, int n, ValuePtr* vals) {
  Isolate* iso = ctx->iso;
  Locker locker(iso);
  Isolate::Scope isolate_scope(iso);
  ContextUse ctx_use(ctx);
  HandleScope handle_scope(iso);
  Local<Context> local_ctx = ctx->ptr.Get(iso);
  Context::Scope context_scope(local_ctx);
  RtnValue rtn = {};
  std::vector<Local<Value>> elements(n);
  for (int i = 0; i < n; i++) {
    if (vals[i] == nullptr) {
      elements[i] = Undefined(iso);
    } else {
      elements[i] = vals[i]->ptr.Get(iso);
    }
  }
  Local<Array> arr = Array::New(iso, elements.data(), n);
  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(iso, arr);
  rtn.value = tracked_value(ctx, val);
  return rtn;
}

// weakValueReleasingCallback is weakValueCallback for a handle the Go side
// handed over entirely: once Go has heard of the collection, the handle is
// freed here rather than by a Release crossing back.
static void weakValueReleasingCallback(const WeakCallbackInfo<m_value>& info) {
  m_value* val = info.GetParameter();
  if (val == nullptr) {
    return;
  }
  val->ptr.Reset();
  goWeakCallback(static_cast<void*>(val));
  if (val->id != 0 && val->ctx != nullptr) {
    val->ctx->vals.remove(val);
  }
  delete val;
}

// weakTokenCallback frees a token-weak handle and reports its token to the
// process's token handler: no Go-side registry per handle, and no closure.
static void weakTokenCallback(const WeakCallbackInfo<m_value>& info) {
  m_value* val = info.GetParameter();
  if (val == nullptr) {
    return;
  }
  int64_t token = val->weak_token;
  val->ptr.Reset();
  if (val->id != 0 && val->ctx != nullptr) {
    val->ctx->vals.remove(val);
  }
  delete val;
  m_ctx* internal = static_cast<m_ctx*>(info.GetIsolate()->GetData(0));
  if (internal != nullptr) {
    internal->collected_tokens.push_back(token);
    return;
  }
  goWeakTokensCallback(&token, 1);
}

// A collection that takes a page's list takes thousands of wrappers, and a
// call into Go for each was most of what telling the embedder cost. Nothing
// of the embedder's runs between a handle's callback and this one, both of
// them inside the collection.
static void deliverCollectedTokens(Isolate* iso, GCType, GCCallbackFlags) {
  m_ctx* internal = static_cast<m_ctx*>(iso->GetData(0));
  if (internal == nullptr || internal->collected_tokens.empty()) {
    return;
  }
  std::vector<int64_t> tokens;
  tokens.swap(internal->collected_tokens);
  goWeakTokensCallback(tokens.data(), static_cast<int>(tokens.size()));
}

// contextWeakCallback runs when V8 collects a context ContextSetWeak made
// weak: nothing reaches its native context any more. The m_ctx stays for
// ContextFree, which an embedder told of the collection calls as it would for
// any context; nothing else may be done with it.
static void contextWeakCallback(const WeakCallbackInfo<m_ctx>& info) {
  m_ctx* ctx = info.GetParameter();
  if (ctx == nullptr) {
    return;
  }
  ctx->ptr.Reset();
  ctx->collected = true;
  goContextCollectedToken(ctx->weak_token);
}

void ContextSetWeak(ContextPtr ctx, int64_t token) {
  if (ctx == nullptr || ctx->ptr.IsEmpty()) {
    return;
  }
  // The module map holds the context's modules strongly, and every module
  // its realm: a weak context has nothing left to import into.
  for (auto& record : ctx->moduleRecords) {
    record.second.Reset();
  }
  ctx->moduleRecords.clear();
  for (auto& failed : ctx->moduleCompileErrors) {
    failed.second.Reset();
  }
  ctx->moduleCompileErrors.clear();
  ctx->importMetaInit.Reset();
  ctx->weak_token = token;
  ctx->ptr.SetWeak(ctx, contextWeakCallback, WeakCallbackType::kParameter);
}

void ContextClearWeak(ContextPtr ctx) {
  if (ctx == nullptr || ctx->ptr.IsEmpty() || !ctx->ptr.IsWeak()) {
    return;
  }
  ctx->ptr.ClearWeak<m_ctx>();
}

// ContextStrongObjectCount counts the values tracked in ctx that hold an
// object strongly: the handles that keep a weak context from being collected
// when the object is the context's own.
int ContextStrongObjectCount(ContextPtr ctx) {
  if (ctx == nullptr) {
    return 0;
  }
  Isolate* iso = ctx->iso;
  Locker locker(iso);
  Isolate::Scope isolate_scope(iso);
  HandleScope handle_scope(iso);
  int n = 0;
  for (m_value* val : ctx->vals) {
    if (val == nullptr || val->ptr.IsEmpty() || val->ptr.IsWeak()) {
      continue;
    }
    if (val->ptr.Get(iso)->IsObject()) {
      n++;
    }
  }
  return n;
}

// weakenedValueCallback runs when V8 collects an object a weakened handle
// named: the handle is emptied, and the m_value stays for whoever releases it.
static void weakenedValueCallback(const WeakCallbackInfo<m_value>& info) {
  m_value* val = info.GetParameter();
  if (val != nullptr) {
    val->ptr.Reset();
  }
}

// ContextWeakenValues makes every strong handle on an object tracked in ctx
// weak, so that none of them keeps the context's realm alive. A handle whose
// object is collected becomes empty; ContextStrengthenValues makes the rest
// strong again.
void ContextWeakenValues(ContextPtr ctx) {
  if (ctx == nullptr) {
    return;
  }
  Isolate* iso = ctx->iso;
  Locker locker(iso);
  Isolate::Scope isolate_scope(iso);
  HandleScope handle_scope(iso);
  for (m_value* val : ctx->vals) {
    if (val == nullptr || val->ptr.IsEmpty() || val->ptr.IsWeak()) {
      continue;
    }
    if (!val->ptr.Get(iso)->IsObject()) {
      continue;
    }
    val->weakened = true;
    val->ptr.SetWeak(val, weakenedValueCallback, WeakCallbackType::kParameter);
  }
}

void ContextStrengthenValues(ContextPtr ctx) {
  if (ctx == nullptr) {
    return;
  }
  for (m_value* val : ctx->vals) {
    if (val == nullptr || !val->weakened) {
      continue;
    }
    val->weakened = false;
    if (!val->ptr.IsEmpty() && val->ptr.IsWeak()) {
      val->ptr.ClearWeak<m_value>();
    }
  }
}

int ContextCollected(ContextPtr ctx) {
  return ctx != nullptr && ctx->collected ? 1 : 0;
}

void ValueSetWeakToken(ValuePtr ptr, int64_t token) {
  if (ptr == nullptr || ptr->ptr.IsEmpty()) {
    return;
  }
  ptr->weak_token = token;
  ptr->ptr.SetWeak(ptr, weakTokenCallback, WeakCallbackType::kParameter);
}

void ValuesSetWeakToken(int n, ValuePtr* ptrs, int64_t* tokens) {
  for (int i = 0; i < n; i++) {
    ValueSetWeakToken(ptrs[i], tokens[i]);
  }
}

void ValueSetWeakReleasing(ValuePtr ptr) {
  if (ptr == nullptr || ptr->ptr.IsEmpty()) {
    return;
  }
  ptr->ptr.SetWeak(ptr, weakValueReleasingCallback,
                   WeakCallbackType::kParameter);
}

void ValuesSetWeak(int n, ValuePtr* ptrs, int releasing) {
  for (int i = 0; i < n; i++) {
    ValuePtr ptr = ptrs[i];
    if (ptr == nullptr || ptr->ptr.IsEmpty()) {
      continue;
    }
    if (releasing) {
      ptr->ptr.SetWeak(ptr, weakValueReleasingCallback,
                       WeakCallbackType::kParameter);
    } else {
      ptr->ptr.SetWeak(ptr, weakValueCallback, WeakCallbackType::kParameter);
    }
  }
}

/********** WebIDL binding shape **********/

// A generated interface is a FunctionTemplate whose prototype carries accessor
// pairs and methods, whose instances carry internal fields, and which inherits
// from its parent interface's template. What follows is what that needs and
// what v8go did not expose.

void FunctionTemplateInherit(TemplatePtr ptr, TemplatePtr parent) {
  LOCAL_TEMPLATE(ptr);
  Local<Template> parent_tmpl = parent->ptr->Get(iso);
  tmpl.As<FunctionTemplate>()->Inherit(parent_tmpl.As<FunctionTemplate>());
}

static TemplatePtr wrapTemplate(Isolate* iso, Local<Template> child) {
  m_template* ot = new m_template;
  ot->iso = iso;
  ot->ptr = new Persistent<Template>(iso, child);
  return ot;
}

TemplatePtr FunctionTemplateInstanceTemplate(TemplatePtr ptr) {
  LOCAL_TEMPLATE(ptr);
  return wrapTemplate(iso, tmpl.As<FunctionTemplate>()->InstanceTemplate());
}

TemplatePtr FunctionTemplatePrototypeTemplate(TemplatePtr ptr) {
  LOCAL_TEMPLATE(ptr);
  return wrapTemplate(iso, tmpl.As<FunctionTemplate>()->PrototypeTemplate());
}

void FunctionTemplateSetClassName(TemplatePtr ptr, const char* name) {
  LOCAL_TEMPLATE(ptr);
  Local<String> class_name =
      String::NewFromUtf8(iso, name, NewStringType::kNormal).ToLocalChecked();
  tmpl.As<FunctionTemplate>()->SetClassName(class_name);
}

void FunctionTemplateSetLength(TemplatePtr ptr, int length) {
  LOCAL_TEMPLATE(ptr);
  tmpl.As<FunctionTemplate>()->SetLength(length);
}

void FunctionTemplateReadOnlyPrototype(TemplatePtr ptr) {
  LOCAL_TEMPLATE(ptr);
  tmpl.As<FunctionTemplate>()->ReadOnlyPrototype();
}

void TemplateSetAccessorProperty(TemplatePtr ptr,
                                 const char* name,
                                 int getter_ref,
                                 int setter_ref,
                                 int attributes) {
  LOCAL_TEMPLATE(ptr);
  Local<String> prop_name =
      String::NewFromUtf8(iso, name, NewStringType::kNormal).ToLocalChecked();

  Local<FunctionTemplate> getter;
  if (getter_ref != kNoCallback) {
    getter = FunctionTemplate::New(iso, FunctionTemplateCallback,
                                   Integer::New(iso, getter_ref));
  }
  Local<FunctionTemplate> setter;
  if (setter_ref != kNoCallback) {
    setter = FunctionTemplate::New(iso, FunctionTemplateCallback,
                                   Integer::New(iso, setter_ref));
  }
  tmpl->SetAccessorProperty(prop_name, getter, setter,
                            static_cast<PropertyAttribute>(attributes));
}

static Local<Symbol> wellKnownSymbol(Isolate* iso, const char* symbol) {
  std::string name(symbol);
  if (name == "toStringTag") {
    return Symbol::GetToStringTag(iso);
  }
  if (name == "iterator") {
    return Symbol::GetIterator(iso);
  }
  if (name == "asyncIterator") {
    return Symbol::GetAsyncIterator(iso);
  }
  if (name == "hasInstance") {
    return Symbol::GetHasInstance(iso);
  }
  if (name == "toPrimitive") {
    return Symbol::GetToPrimitive(iso);
  }
  if (name == "unscopables") {
    return Symbol::GetUnscopables(iso);
  }
  return Local<Symbol>();
}

void TemplateSetSymbolValue(TemplatePtr ptr,
                            const char* symbol,
                            ValuePtr val,
                            int attributes) {
  LOCAL_TEMPLATE(ptr);
  Local<Symbol> key = wellKnownSymbol(iso, symbol);
  if (key.IsEmpty()) {
    return;
  }
  Local<Value> value = val->ptr.Get(iso);
  tmpl->Set(key, value, static_cast<PropertyAttribute>(attributes));
}

TemplatePtr TemplateSetSymbolMethod(TemplatePtr ptr,
                                    const char* symbol,
                                    int callback_ref) {
  LOCAL_TEMPLATE(ptr);
  Local<Symbol> key = wellKnownSymbol(iso, symbol);
  if (key.IsEmpty()) {
    return nullptr;
  }
  Local<FunctionTemplate> child = FunctionTemplate::New(
      iso, FunctionTemplateCallback, Integer::New(iso, callback_ref));
  tmpl->Set(key, child);
  return wrapTemplate(iso, child);
}

/********** Property interceptors **********/

// The DOM is full of objects whose property names are not known in advance:
// document.forms.myForm, collection[3], localStorage.token, el.dataset.userId.
// Defining each name eagerly is slower than intercepting and observably wrong
// — a name that appears after the object was built is simply absent.
//
// One Go callback per operation, dispatched through the same registry
// FunctionTemplateCallback uses. The Go side receives the property name as the
// single argument (or the index as a number) and the receiver as `this`, so an
// embedder writes an interceptor the way it writes any other callback.

extern "C++" {
namespace {

// The callback refs of one handler, by operation. V8 gives a handler a single
// Data slot, so the slot holds an index into this table rather than one ref:
// the operations of one interceptor reach their own Go callbacks, not the
// getter's (the enumerator used to call the getter's ref, with no key).
//
// The table only grows. A template is built once per realm shape, so it holds
// a handful of entries for the life of the process; entries are copied out
// under the lock, so a push from another isolate's thread cannot move one
// under a reader.
enum InterceptorOp {
  kOpGetter = 0,
  kOpSetter,
  kOpQuery,
  kOpDeleter,
  kOpEnumerator,
  kOpDefiner,
  kOpDescriptor,
  kOpCount
};

struct InterceptorRefs {
  int refs[kOpCount];
};

std::mutex interceptor_refs_mu;
std::vector<InterceptorRefs> interceptor_refs;

int registerInterceptorRefs(const int* refs) {
  InterceptorRefs entry;
  for (int i = 0; i < kOpCount; i++) {
    entry.refs[i] = refs[i];
  }
  std::lock_guard<std::mutex> lock(interceptor_refs_mu);
  interceptor_refs.push_back(entry);
  return static_cast<int>(interceptor_refs.size() - 1);
}

// A handler whose callbacks are all a callback table's (snapshot.go) does not
// use the table above: its Data slot would name an entry of this process's
// table, which a snapshot taken here and read in another process would not
// have. Such a handler's callbacks are registered one after another, in
// operation order, so the slot carries them itself, as a negative integer:
// -(first << kOpCount | mask), mask having a bit per operation given and
// first the table index (positive) of the first one. See
// encodeTableInterceptorRefs.
int encodeTableInterceptorRefs(const int* refs) {
  int mask = 0;
  int first = 0;
  int next = 0;
  for (int i = 0; i < kOpCount; i++) {
    if (refs[i] == kNoCallback) {
      continue;
    }
    if (refs[i] >= 0) {
      return 0;  // an isolate's ref: the process table it is
    }
    int k = -refs[i];
    if (mask == 0) {
      first = k;
    } else if (k != next) {
      return 0;  // not consecutive
    }
    next = k + 1;
    mask |= 1 << i;
  }
  if (mask == 0 || first >= (1 << (30 - kOpCount))) {
    return 0;
  }
  return -((first << kOpCount) | mask);
}

int interceptorRef(Local<Value> data, InterceptorOp op) {
  if (data.IsEmpty() || !data->IsInt32()) {
    return kNoCallback;
  }
  int index = data.As<Int32>()->Value();
  if (index < 0) {
    int v = -index;
    int mask = v & ((1 << kOpCount) - 1);
    int first = v >> kOpCount;
    if ((mask & (1 << op)) == 0) {
      return kNoCallback;
    }
    int before = 0;
    for (int i = 0; i < op; i++) {
      if (mask & (1 << i)) {
        before++;
      }
    }
    return -(first + before);
  }
  std::lock_guard<std::mutex> lock(interceptor_refs_mu);
  if (static_cast<size_t>(index) >= interceptor_refs.size()) {
    return kNoCallback;
  }
  return interceptor_refs[index].refs[op];
}

// interceptorContext finds the Go context of the running realm and the ref of
// this operation's callback, or answers false when there is none to call (no
// callback for the operation, or a closed context — the interceptor then
// declines rather than dereferencing null in tracked_value; see
// FunctionTemplateCallback).
template <typename T>
bool interceptorContext(const PropertyCallbackInfo<T>& info,
                        InterceptorOp op,
                        int* ctx_ref,
                        m_ctx** ctx,
                        int* callback_ref,
                        int* table_ref) {
  *callback_ref = interceptorRef(info.Data(), op);
  if (*callback_ref == kNoCallback) {
    return false;
  }
  Isolate* iso = info.GetIsolate();
  Local<Context> local_ctx = iso->GetCurrentContext();
  if (local_ctx.IsEmpty()) {
    return false;
  }
  Local<Value> ref_val = local_ctx->GetEmbedderData(1);
  if (ref_val.IsEmpty() || !ref_val->IsInt32()) {
    return false;
  }
  *ctx_ref = ref_val.As<Integer>()->Value();
  *ctx = contextOf(iso, *ctx_ref);
  *table_ref = *ctx_ref;
  if (*callback_ref < 0) {
    *table_ref = tableContextRef(iso, info.Holder(), *ctx_ref);
  }
  return *ctx != nullptr;
}

// callInterceptor invokes the Go callback with |args| and the holder as
// `this`, and answers the returned value (nullptr when the Go side declined).
// The holder, not the receiver: for an interceptor on a prototype — the
// window's named properties object — the receiver is the window, and the
// object whose names are asked for is the holder.
ValuePtr callInterceptor(Isolate* iso,
                         Local<Object> self,
                         Local<Value>* args,
                         int argc,
                         int ctx_ref,
                         m_ctx* ctx,
                         int callback_ref,
                         int table_ref) {
  ContextUse ctx_use(ctx);
  ValuePtr thisAndArgs[3];
  ValueNote notes[3];
  CallValues values(iso, ctx, thisAndArgs, notes);
  values.add(self);
  for (int i = 0; i < argc && i < 2; i++) {
    values.add(args[i]);
  }
  int64_t this_field0 = kNoInternalField;
  if (notes[0].kind & NoteField) {
    this_field0 = notes[0].num;
  }
  ValuePtr val = goFunctionCallbackIn(ctx_ref, table_ref, callback_ref,
                                      thisAndArgs, notes, argc, this_field0,
                                      &values.release);
  // The caller reads the answer after this frame is gone, so one that is the
  // receiver or an argument is not freed with the rest.
  for (int i = 0; val != nullptr && i <= argc && i < 3; i++) {
    if (thisAndArgs[i] == val) {
      values.release = 0;
    }
  }
  return val;
}

// invoke runs one operation's callback and answers its result, or an empty
// handle when the Go side declined (no callback, nil, or undefined). An
// exception the callback threw makes the operation intercepted: V8 then
// propagates it, which is what a throwing named getter or setter means.
template <typename T>
Intercepted invoke(const PropertyCallbackInfo<T>& info,
                   InterceptorOp op,
                   Local<Value>* args,
                   int argc,
                   Local<Value>* out) {
  int ctx_ref, callback_ref, table_ref;
  m_ctx* ctx;
  if (!interceptorContext(info, op, &ctx_ref, &ctx, &callback_ref, &table_ref)) {
    return Intercepted::kNo;
  }
  Isolate* iso = info.GetIsolate();
  ValuePtr val = callInterceptor(iso, info.Holder(), args, argc, ctx_ref, ctx,
                                 callback_ref, table_ref);
  if (iso->HasPendingException()) {
    return Intercepted::kYes;
  }
  if (val == nullptr) {
    return Intercepted::kNo;
  }
  Local<Value> result = val->ptr.Get(iso);
  if (result->IsUndefined()) {
    return Intercepted::kNo;  // declined, expressed as undefined
  }
  *out = result;
  return Intercepted::kYes;
}

// The getters answer Intercepted::kYes when they handled the request and kNo
// when V8 should keep looking — the object's own properties, then its
// prototype chain. Answering kYes with undefined would make every unknown name
// on a collection resolve to undefined and stop the lookup, which is how
// `document.forms.constructor` would come back undefined.
Intercepted getterResult(const PropertyCallbackInfo<Value>& info,
                         Local<Value> key) {
  Local<Value> out;
  Intercepted r = invoke(info, kOpGetter, &key, 1, &out);
  if (r == Intercepted::kYes && !out.IsEmpty()) {
    info.GetReturnValue().Set(out);
  }
  return r;
}

// The setter, deleter and definer answer a boolean: true when the operation
// succeeded, false when it failed — V8 then throws a TypeError in strict code
// and fails silently in sloppy code, as [[Set]], [[Delete]] and
// [[DefineOwnProperty]] returning false do.
template <typename T>
Intercepted booleanResult(const PropertyCallbackInfo<T>& info,
                          InterceptorOp op,
                          Local<Value>* args,
                          int argc) {
  Local<Value> out;
  Intercepted r = invoke(info, op, args, argc, &out);
  if (r == Intercepted::kYes && !out.IsEmpty()) {
    info.GetReturnValue().Set(out->BooleanValue(info.GetIsolate()));
  }
  return r;
}

Intercepted queryResult(const PropertyCallbackInfo<Integer>& info,
                        Local<Value> key) {
  Local<Value> out;
  Intercepted r = invoke(info, kOpQuery, &key, 1, &out);
  if (r == Intercepted::kYes && !out.IsEmpty() && out->IsNumber()) {
    info.GetReturnValue().Set(
        Integer::New(info.GetIsolate(),
                     static_cast<int32_t>(out.As<Number>()->Value())));
  }
  return r;
}

Intercepted descriptorResult(const PropertyCallbackInfo<Value>& info,
                             Local<Value> key) {
  Local<Value> out;
  Intercepted r = invoke(info, kOpDescriptor, &key, 1, &out);
  if (r == Intercepted::kYes && !out.IsEmpty()) {
    if (!out->IsObject()) {
      return Intercepted::kNo;
    }
    info.GetReturnValue().Set(out);
  }
  return r;
}

// interceptorDescriptorObject spells a PropertyDescriptor as the object
// Object.getOwnPropertyDescriptor would give, with only the fields present.
Local<Value> interceptorDescriptorObject(Isolate* iso, const PropertyDescriptor& desc) {
  Local<Context> ctx = iso->GetCurrentContext();
  Local<Object> obj = Object::New(iso);
  auto set = [&](const char* name, Local<Value> v) {
    obj->Set(ctx, String::NewFromUtf8(iso, name).ToLocalChecked(), v).Check();
  };
  if (desc.has_value()) set("value", desc.value());
  if (desc.has_writable()) set("writable", Boolean::New(iso, desc.writable()));
  if (desc.has_get()) set("get", desc.get());
  if (desc.has_set()) set("set", desc.set());
  if (desc.has_enumerable())
    set("enumerable", Boolean::New(iso, desc.enumerable()));
  if (desc.has_configurable())
    set("configurable", Boolean::New(iso, desc.configurable()));
  return obj;
}

Local<Value> indexKey(Isolate* iso, uint32_t index) {
  return Integer::NewFromUnsigned(iso, index);
}

Intercepted namedGetter(Local<Name> name,
                        const PropertyCallbackInfo<Value>& info) {
  return getterResult(info, name);
}

Intercepted indexedGetter(uint32_t index,
                          const PropertyCallbackInfo<Value>& info) {
  return getterResult(info, indexKey(info.GetIsolate(), index));
}

Intercepted namedSetter(Local<Name> name,
                        Local<Value> value,
                        const PropertyCallbackInfo<Boolean>& info) {
  Local<Value> args[2] = {name, value};
  return booleanResult(info, kOpSetter, args, 2);
}

Intercepted indexedSetter(uint32_t index,
                          Local<Value> value,
                          const PropertyCallbackInfo<Boolean>& info) {
  Local<Value> args[2] = {indexKey(info.GetIsolate(), index), value};
  return booleanResult(info, kOpSetter, args, 2);
}

Intercepted namedQuery(Local<Name> name,
                       const PropertyCallbackInfo<Integer>& info) {
  return queryResult(info, name);
}

Intercepted indexedQuery(uint32_t index,
                         const PropertyCallbackInfo<Integer>& info) {
  return queryResult(info, indexKey(info.GetIsolate(), index));
}

Intercepted namedDeleter(Local<Name> name,
                         const PropertyCallbackInfo<Boolean>& info) {
  Local<Value> key = name;
  return booleanResult(info, kOpDeleter, &key, 1);
}

Intercepted indexedDeleter(uint32_t index,
                           const PropertyCallbackInfo<Boolean>& info) {
  Local<Value> key = indexKey(info.GetIsolate(), index);
  return booleanResult(info, kOpDeleter, &key, 1);
}

Intercepted namedDefiner(Local<Name> name,
                         const PropertyDescriptor& desc,
                         const PropertyCallbackInfo<Boolean>& info) {
  Local<Value> args[2] = {name, interceptorDescriptorObject(info.GetIsolate(), desc)};
  return booleanResult(info, kOpDefiner, args, 2);
}

Intercepted indexedDefiner(uint32_t index,
                           const PropertyDescriptor& desc,
                           const PropertyCallbackInfo<Boolean>& info) {
  Local<Value> args[2] = {indexKey(info.GetIsolate(), index),
                          interceptorDescriptorObject(info.GetIsolate(), desc)};
  return booleanResult(info, kOpDefiner, args, 2);
}

Intercepted namedDescriptor(Local<Name> name,
                            const PropertyCallbackInfo<Value>& info) {
  return descriptorResult(info, name);
}

Intercepted indexedDescriptor(uint32_t index,
                              const PropertyCallbackInfo<Value>& info) {
  return descriptorResult(info, indexKey(info.GetIsolate(), index));
}

// The enumerator answers an array: of names for a named handler, of indices
// (as numbers or strings) for an indexed one.
void enumerator(const PropertyCallbackInfo<Array>& info) {
  int ctx_ref, callback_ref, table_ref;
  m_ctx* ctx;
  if (!interceptorContext(info, kOpEnumerator, &ctx_ref, &ctx, &callback_ref,
                          &table_ref)) {
    return;
  }
  Isolate* iso = info.GetIsolate();
  ValuePtr val = callInterceptor(iso, info.Holder(), nullptr, 0, ctx_ref, ctx,
                                 callback_ref, table_ref);
  if (val == nullptr) {
    return;
  }
  Local<Value> result = val->ptr.Get(iso);
  if (result->IsArray()) {
    info.GetReturnValue().Set(result.As<Array>());
  }
}

PropertyHandlerFlags handlerFlags(int flags) {
  PropertyHandlerFlags out = PropertyHandlerFlags::kNone;
  if (flags & 1) {
    out = static_cast<PropertyHandlerFlags>(static_cast<int>(out) |
                                            static_cast<int>(PropertyHandlerFlags::kNonMasking));
  }
  if (flags & 2) {
    out = static_cast<PropertyHandlerFlags>(
        static_cast<int>(out) |
        static_cast<int>(PropertyHandlerFlags::kOnlyInterceptStrings));
  }
  if (flags & 4) {
    out = static_cast<PropertyHandlerFlags>(
        static_cast<int>(out) |
        static_cast<int>(PropertyHandlerFlags::kHasNoSideEffect));
  }
  return out;
}

}  // namespace
}  // extern "C++"

void ObjectTemplateSetPropertyInterceptor(TemplatePtr ptr,
                                          int indexed,
                                          int getter_ref,
                                          int setter_ref,
                                          int query_ref,
                                          int deleter_ref,
                                          int enumerator_ref,
                                          int definer_ref,
                                          int descriptor_ref,
                                          int flags) {
  LOCAL_TEMPLATE(ptr);
  Local<ObjectTemplate> obj_tmpl = tmpl.As<ObjectTemplate>();
  int refs[kOpCount] = {getter_ref,     setter_ref,  query_ref,     deleter_ref,
                        enumerator_ref, definer_ref, descriptor_ref};
  int encoded = encodeTableInterceptorRefs(refs);
  Local<Value> data = Integer::New(
      iso, encoded < 0 ? encoded : registerInterceptorRefs(refs));
  // V8 asks query OR descriptor, never both: a handler with a descriptor
  // callback answers [[GetOwnProperty]] through it, and one with a query
  // callback through the attributes. Passing only the ones given keeps the
  // other path V8's own.
  if (indexed) {
    IndexedPropertyHandlerConfiguration config(
        getter_ref != kNoCallback ? indexedGetter : nullptr,
        setter_ref != kNoCallback ? indexedSetter : nullptr,
        query_ref != kNoCallback ? indexedQuery : nullptr,
        deleter_ref != kNoCallback ? indexedDeleter : nullptr,
        enumerator_ref != kNoCallback ? enumerator : nullptr,
        definer_ref != kNoCallback ? indexedDefiner : nullptr,
        descriptor_ref != kNoCallback ? indexedDescriptor : nullptr, data,
        handlerFlags(flags));
    obj_tmpl->SetHandler(config);
    return;
  }
  NamedPropertyHandlerConfiguration config(
      getter_ref != kNoCallback ? namedGetter : nullptr,
      setter_ref != kNoCallback ? namedSetter : nullptr,
      query_ref != kNoCallback ? namedQuery : nullptr,
      deleter_ref != kNoCallback ? namedDeleter : nullptr,
      enumerator_ref != kNoCallback ? enumerator : nullptr,
      definer_ref != kNoCallback ? namedDefiner : nullptr,
      descriptor_ref != kNoCallback ? namedDescriptor : nullptr, data,
      handlerFlags(flags));
  obj_tmpl->SetHandler(config);
}

void ObjectTemplateSetNamedPropertyHandler(TemplatePtr ptr,
                                           int getter_ref,
                                           int setter_ref,
                                           int query_ref,
                                           int deleter_ref,
                                           int enumerator_ref,
                                           int flags) {
  if (getter_ref == kNoCallback) {
    return;
  }
  ObjectTemplateSetPropertyInterceptor(ptr, 0, getter_ref, setter_ref,
                                       query_ref, deleter_ref, enumerator_ref,
                                       kNoCallback, kNoCallback, flags);
}

void ObjectTemplateSetIndexedPropertyHandler(TemplatePtr ptr,
                                             int getter_ref,
                                             int setter_ref,
                                             int query_ref,
                                             int deleter_ref,
                                             int enumerator_ref,
                                             int flags) {
  if (getter_ref == kNoCallback) {
    return;
  }
  ObjectTemplateSetPropertyInterceptor(ptr, 1, getter_ref, setter_ref,
                                       query_ref, deleter_ref, enumerator_ref,
                                       kNoCallback, kNoCallback, flags);
}

void ObjectTemplateSetImmutableProto(TemplatePtr ptr) {
  LOCAL_TEMPLATE(ptr);
  tmpl.As<ObjectTemplate>()->SetImmutableProto();
}

// ---- cross-origin access through a global proxy ----------------------------
//
// A WindowProxy is one object for the whole life of its browsing context, and
// a reference taken while the window was same-origin keeps being handed
// around after it navigates somewhere that is not: `const w = open();
// w.location = crossOrigin; ...; w.close()`. V8 refuses every property of a
// global proxy whose context carries another security token, so such a
// reference became an object nothing could be done with — not even the
// postMessage, close and location HTML lets through. The access check below
// answers "no" (two contexts with one token never reach it: V8 compares the
// tokens first), and the handler is what V8 consults for a refused access:
// it asks the ACCESSING context's hook, a function the embedder stored with
// ContextSetCrossOriginHook, which knows the allowlist. A context with no hook
// refuses as before.
//
// The hook is called as hook(receiver, key, op, value) with op one of the
// constants below; it may throw, and the exception is the access's.
//
//   kXOGet        [[Get]]: the value.
//   kXOSet        [[Set]] of value.
//   kXOHas        [[HasProperty]]: false or undefined when absent, true for a
//                 non-enumerable property, or the PropertyAttribute bits.
//   kXODelete     [[Delete]].
//   kXOKeys       [[OwnPropertyKeys]]: an array of names and symbols.
//   kXODescriptor [[GetOwnProperty]]: a descriptor object, or undefined.
//   kXODefine     [[DefineOwnProperty]] of the descriptor object value.
//   kXORefused    an operation V8 has no interceptor for ([[SetPrototypeOf]],
//                 [[PreventExtensions]], a definition): value is the
//                 v8::AccessType. The hook throws; if it does not, the
//                 operation throws V8's own TypeError.
static const int kCrossOriginHookSlot = 2;
enum CrossOriginOp {
  kXOGet = 0,
  kXOSet = 1,
  kXOHas = 2,
  kXODelete = 3,
  kXOKeys = 4,
  kXODescriptor = 5,
  kXODefine = 6,
  kXORefused = 7,
};

namespace {

bool denyCrossOriginAccess(Local<Context>, Local<Object>, Local<Value>) {
  return false;
}

// tokenCrossOriginAccess is V8's own rule for a global proxy, for an ordinary
// object: the accessing context may touch it when it is the object's creation
// context or carries the same security token. See
// ObjectTemplateSetCrossOriginHandlerByToken.
bool tokenCrossOriginAccess(Local<Context> accessing,
                            Local<Object> accessed,
                            Local<Value>) {
  if (accessing.IsEmpty()) {
    return false;
  }
  Isolate* iso = Isolate::GetCurrent();
  Local<Context> creation;
  if (!accessed->GetCreationContext(iso).ToLocal(&creation)) {
    return false;
  }
  if (creation == accessing) {
    return true;
  }
  return creation->GetSecurityToken()->StrictEquals(
      accessing->GetSecurityToken());
}

// crossOriginCall runs the accessing context's hook. It answers false when
// there is no hook, and otherwise true with *result empty when the hook threw.
bool crossOriginCall(Isolate* iso,
                     Local<Object> receiver,
                     Local<Value> key,
                     int op,
                     Local<Value> value,
                     Local<Value>* result) {
  Local<Context> ctx = iso->GetCurrentContext();
  if (ctx.IsEmpty() ||
      ctx->GetNumberOfEmbedderDataFields() <= uint32_t(kCrossOriginHookSlot)) {
    return false;
  }
  Local<Value> hook = ctx->GetEmbedderData(kCrossOriginHookSlot);
  if (hook.IsEmpty() || !hook->IsFunction()) {
    return false;
  }
  Local<Value> argv[4] = {receiver, key, Integer::New(iso, op),
                          value.IsEmpty() ? Local<Value>(Undefined(iso)) : value};
  MaybeLocal<Value> out =
      hook.As<Function>()->Call(ctx, Undefined(iso), 4, argv);
  *result = out.IsEmpty() ? Local<Value>() : out.ToLocalChecked();
  return true;
}

Intercepted xoGet(Isolate* iso, Local<Object> self, Local<Value> key,
                  const PropertyCallbackInfo<Value>& info) {
  Local<Value> r;
  if (!crossOriginCall(iso, self, key, kXOGet, Local<Value>(), &r)) {
    return Intercepted::kNo;
  }
  if (!r.IsEmpty()) {
    info.GetReturnValue().Set(r);
  }
  return Intercepted::kYes;
}

Intercepted xoSet(Isolate* iso, Local<Object> self, Local<Value> key,
                  Local<Value> value) {
  Local<Value> r;
  if (!crossOriginCall(iso, self, key, kXOSet, value, &r)) {
    return Intercepted::kNo;
  }
  return Intercepted::kYes;
}

Intercepted xoHas(Isolate* iso, Local<Object> self, Local<Value> key,
                  const PropertyCallbackInfo<Integer>& info) {
  Local<Value> r;
  if (!crossOriginCall(iso, self, key, kXOHas, Local<Value>(), &r)) {
    return Intercepted::kNo;
  }
  if (r.IsEmpty()) {
    return Intercepted::kYes;  // threw
  }
  if (r->IsNumber()) {
    info.GetReturnValue().Set(
        Integer::New(iso, int32_t(r.As<Number>()->Value())));
    return Intercepted::kYes;
  }
  if (!r->BooleanValue(iso)) {
    return Intercepted::kNo;
  }
  info.GetReturnValue().Set(Integer::New(iso, PropertyAttribute::DontEnum));
  return Intercepted::kYes;
}

Intercepted xoDescriptor(Isolate* iso, Local<Object> self, Local<Value> key,
                         const PropertyCallbackInfo<Value>& info) {
  Local<Value> r;
  if (!crossOriginCall(iso, self, key, kXODescriptor, Local<Value>(), &r)) {
    return Intercepted::kNo;
  }
  if (r.IsEmpty()) {
    return Intercepted::kYes;  // threw
  }
  if (!r->IsObject()) {
    return Intercepted::kNo;
  }
  info.GetReturnValue().Set(r);
  return Intercepted::kYes;
}

// descriptorObject is desc as the object Object.defineProperty takes.
static Local<Value> descriptorObject(Isolate* iso, const PropertyDescriptor& desc) {
  Local<Context> ctx = iso->GetCurrentContext();
  Local<Object> obj = Object::New(iso);
  auto set = [&](const char* name, Local<Value> v) {
    obj->Set(ctx, String::NewFromUtf8(iso, name).ToLocalChecked(), v).Check();
  };
  if (desc.has_value()) set("value", desc.value());
  if (desc.has_get()) set("get", desc.get());
  if (desc.has_set()) set("set", desc.set());
  if (desc.has_writable()) set("writable", Boolean::New(iso, desc.writable()));
  if (desc.has_enumerable())
    set("enumerable", Boolean::New(iso, desc.enumerable()));
  if (desc.has_configurable())
    set("configurable", Boolean::New(iso, desc.configurable()));
  return obj;
}

Intercepted xoDefine(Isolate* iso, Local<Object> self, Local<Value> key,
                     const PropertyDescriptor& desc) {
  Local<Value> r;
  if (!crossOriginCall(iso, self, key, kXODefine, descriptorObject(iso, desc),
                       &r)) {
    return Intercepted::kNo;
  }
  return Intercepted::kYes;
}

// xoFailedAccessCheck is V8's failed-access-check callback for the isolate:
// the operations a refused access has no interceptor for land here, and the
// accessing context's hook decides what they throw. Whatever happens, they
// throw: V8 treats a callback that returns quietly as having allowed nothing
// and carries on as if the property were absent.
void xoFailedAccessCheck(Local<Object> target, AccessType type,
                         Local<Value>) {
  Isolate* iso = Isolate::GetCurrent();
  Local<Value> r;
  if (crossOriginCall(iso, target, Undefined(iso), kXORefused,
                      Integer::New(iso, int(type)), &r) &&
      r.IsEmpty()) {
    return;  // the hook threw
  }
  iso->ThrowException(Exception::TypeError(
      String::NewFromUtf8Literal(iso, "no access")));
}

Intercepted xoDelete(Isolate* iso, Local<Object> self, Local<Value> key,
                     const PropertyCallbackInfo<Boolean>& info) {
  Local<Value> r;
  if (!crossOriginCall(iso, self, key, kXODelete, Local<Value>(), &r)) {
    return Intercepted::kNo;
  }
  if (!r.IsEmpty()) {
    info.GetReturnValue().Set(r->BooleanValue(iso));
  }
  return Intercepted::kYes;
}

void xoKeys(const PropertyCallbackInfo<Array>& info) {
  Isolate* iso = info.GetIsolate();
  Local<Value> r;
  if (!crossOriginCall(iso, info.Holder(), Undefined(iso), kXOKeys,
                       Local<Value>(), &r) ||
      r.IsEmpty() || !r->IsArray()) {
    return;
  }
  info.GetReturnValue().Set(r.As<Array>());
}

Intercepted xoNamedGetter(Local<Name> name,
                          const PropertyCallbackInfo<Value>& info) {
  return xoGet(info.GetIsolate(), info.Holder(), name, info);
}
Intercepted xoNamedSetter(Local<Name> name,
                          Local<Value> value,
                          const PropertyCallbackInfo<Boolean>& info) {
  return xoSet(info.GetIsolate(), info.Holder(), name, value);
}
Intercepted xoNamedQuery(Local<Name> name,
                         const PropertyCallbackInfo<Integer>& info) {
  return xoHas(info.GetIsolate(), info.Holder(), name, info);
}
Intercepted xoNamedDeleter(Local<Name> name,
                           const PropertyCallbackInfo<Boolean>& info) {
  return xoDelete(info.GetIsolate(), info.Holder(), name, info);
}
Intercepted xoIndexedGetter(uint32_t index,
                            const PropertyCallbackInfo<Value>& info) {
  Isolate* iso = info.GetIsolate();
  return xoGet(iso, info.Holder(), Integer::NewFromUnsigned(iso, index), info);
}
Intercepted xoIndexedSetter(uint32_t index,
                            Local<Value> value,
                            const PropertyCallbackInfo<Boolean>& info) {
  Isolate* iso = info.GetIsolate();
  return xoSet(iso, info.Holder(), Integer::NewFromUnsigned(iso, index), value);
}
Intercepted xoIndexedQuery(uint32_t index,
                           const PropertyCallbackInfo<Integer>& info) {
  Isolate* iso = info.GetIsolate();
  return xoHas(iso, info.Holder(), Integer::NewFromUnsigned(iso, index), info);
}
Intercepted xoNamedDescriptor(Local<Name> name,
                              const PropertyCallbackInfo<Value>& info) {
  return xoDescriptor(info.GetIsolate(), info.Holder(), name, info);
}
Intercepted xoNamedDefiner(Local<Name> name,
                           const PropertyDescriptor& desc,
                           const PropertyCallbackInfo<Boolean>& info) {
  return xoDefine(info.GetIsolate(), info.Holder(), name, desc);
}
Intercepted xoIndexedDescriptor(uint32_t index,
                                const PropertyCallbackInfo<Value>& info) {
  Isolate* iso = info.GetIsolate();
  return xoDescriptor(iso, info.Holder(), Integer::NewFromUnsigned(iso, index),
                      info);
}
Intercepted xoIndexedDefiner(uint32_t index,
                             const PropertyDescriptor& desc,
                             const PropertyCallbackInfo<Boolean>& info) {
  Isolate* iso = info.GetIsolate();
  return xoDefine(iso, info.Holder(), Integer::NewFromUnsigned(iso, index),
                  desc);
}
Intercepted xoIndexedDeleter(uint32_t index,
                             const PropertyCallbackInfo<Boolean>& info) {
  Isolate* iso = info.GetIsolate();
  return xoDelete(iso, info.Holder(), Integer::NewFromUnsigned(iso, index), info);
}

}  // namespace

static void setCrossOriginHandler(Isolate* iso,
                                  Local<ObjectTemplate> obj_tmpl,
                                  AccessCheckCallback check) {
  NamedPropertyHandlerConfiguration named(xoNamedGetter, xoNamedSetter,
                                          xoNamedQuery, xoNamedDeleter, xoKeys);
  named.definer = xoNamedDefiner;
  named.descriptor = xoNamedDescriptor;
  // The own keys are answered once, by the named handler.
  IndexedPropertyHandlerConfiguration indexed(
      xoIndexedGetter, xoIndexedSetter, xoIndexedQuery, xoIndexedDeleter,
      nullptr);
  indexed.definer = xoIndexedDefiner;
  indexed.descriptor = xoIndexedDescriptor;
  obj_tmpl->SetAccessCheckCallbackAndHandler(check, named, indexed);
  // What a refused access has no interceptor for is the accessing context's
  // hook's to throw, too (ContextUse installs it per thread).
  iso->SetFailedAccessCheckCallbackFunction(xoFailedAccessCheck);
}

void ObjectTemplateSetCrossOriginHandler(TemplatePtr ptr) {
  LOCAL_TEMPLATE(ptr);
  setCrossOriginHandler(iso, tmpl.As<ObjectTemplate>(), denyCrossOriginAccess);
}

// ObjectTemplateSetCrossOriginHandlerByToken: as above, but an instance lets
// through every context its own creation context shares a security token
// with, and only the others reach the accessing context's hook.
void ObjectTemplateSetCrossOriginHandlerByToken(TemplatePtr ptr) {
  LOCAL_TEMPLATE(ptr);
  setCrossOriginHandler(iso, tmpl.As<ObjectTemplate>(), tokenCrossOriginAccess);
}

/********** Context **********/

#define LOCAL_CONTEXT(ctx)                      \
  Isolate* iso = ctx->iso;                      \
  IsolateEntry iso_entry(iso);                  \
  ContextUse ctx_use(ctx);                      \
  HandleScope handle_scope(iso);                \
  TryCatch try_catch(iso);                      \
  Local<Context> local_ctx = ctx->ptr.Get(iso); \
  Context::Scope context_scope(local_ctx);

// The global proxies parked between a context's teardown and its successor's
// creation, keyed by the outgoing context's own reference number. Not by
// isolate: a tab and every frame in it share one, and an isolate-wide slot let
// a frame adopt the page's window.
// ---- embedder extensions --------------------------------------------------

void RegisterExtensionSource(const char* name,
                             const char* source,
                             int source_len,
                             const char** deps,
                             int dep_count) {
  // V8 keeps the extension, and the strings it was built from, for the life
  // of the process: copied here and never freed on purpose.
  char* name_copy = strdup(name);
  char* source_copy = static_cast<char*>(malloc(source_len + 1));
  memcpy(source_copy, source, source_len);
  source_copy[source_len] = 0;
  const char** deps_copy = nullptr;
  if (dep_count > 0) {
    deps_copy = static_cast<const char**>(malloc(sizeof(char*) * dep_count));
    for (int i = 0; i < dep_count; i++) {
      deps_copy[i] = strdup(deps[i]);
    }
  }
  v8::RegisterExtension(std::make_unique<v8::Extension>(
      name_copy, source_copy, dep_count, deps_copy, source_len));
}

// The extensions each isolate's new contexts install. The names are owned
// here; the pointer vector is what ExtensionConfiguration reads.
struct contextExtensions {
  std::vector<std::string> names;
  std::vector<const char*> ptrs;
};

static std::unordered_map<Isolate*, contextExtensions>& isolateExtensions() {
  static auto* m = new std::unordered_map<Isolate*, contextExtensions>();
  return *m;
}

void IsolateSetContextExtensions(IsolatePtr iso, const char** names, int count) {
  auto& all = isolateExtensions();
  if (count <= 0) {
    all.erase(iso);
    return;
  }
  contextExtensions& ext = all[iso];
  ext.names.assign(names, names + count);
  ext.ptrs.clear();
  for (auto& n : ext.names) {
    ext.ptrs.push_back(n.c_str());
  }
}

// newContextWithExtensions is Context::New with the isolate's configured
// extensions, when it has any.
static Local<Context> newContextWithExtensions(
    Isolate* iso,
    Local<ObjectTemplate> global_template,
    MaybeLocal<Value> global_object) {
  auto& all = isolateExtensions();
  auto it = all.find(iso);
  if (it == all.end() || it->second.ptrs.empty()) {
    return Context::New(iso, nullptr, global_template, global_object);
  }
  ExtensionConfiguration config(static_cast<int>(it->second.ptrs.size()),
                                it->second.ptrs.data());
  return Context::New(iso, &config, global_template, global_object);
}

static std::unordered_map<int, Global<Value>>& keptGlobals() {
  static std::unordered_map<int, Global<Value>> kept;
  return kept;
}

// keptGlobalIsolates is the isolate each kept global belongs to, so a
// creator cutting its blob releases its own and no other isolate's.
static std::unordered_map<int, Isolate*>& keptGlobalIsolates() {
  static std::unordered_map<int, Isolate*> isolates;
  return isolates;
}

int ContextKeepGlobal(ContextPtr ctx, int ref) {
  if (ctx == nullptr || ref == 0) {
    return 0;
  }
  Isolate* iso = ctx->iso;
  Locker locker(iso);
  Isolate::Scope isolate_scope(iso);
  HandleScope handle_scope(iso);
  Local<Context> local_ctx = ctx->ptr.Get(iso);
  if (local_ctx.IsEmpty()) {
    return 0;
  }
  Local<Object> proxy = local_ctx->Global();
  if (proxy.IsEmpty()) {
    return 0;
  }
  local_ctx->DetachGlobal();
  keptGlobals()[ref].Reset(iso, proxy);
  keptGlobalIsolates()[ref] = iso;
  return 1;
}

ContextPtr NewContextAdoptingGlobal(IsolatePtr iso,
                                    TemplatePtr global_template_ptr,
                                    int ref,
                                    int adopt_from) {
  Locker locker(iso);
  Isolate::Scope isolate_scope(iso);
  HandleScope handle_scope(iso);

  Local<ObjectTemplate> global_template;
  if (global_template_ptr != nullptr) {
    global_template = global_template_ptr->ptr->Get(iso).As<ObjectTemplate>();
  } else {
    global_template = ObjectTemplate::New(iso);
  }

  MaybeLocal<Value> global_object;
  auto& kept = keptGlobals();
  auto it = kept.find(adopt_from);
  if (it != kept.end()) {
    if (!it->second.IsEmpty()) {
      global_object = MaybeLocal<Value>(it->second.Get(iso));
    }
    it->second.Reset();
    kept.erase(it);
    keptGlobalIsolates().erase(adopt_from);
  }

  Local<Context> local_ctx =
      newContextWithExtensions(iso, global_template, global_object);
  local_ctx->SetEmbedderData(1, Integer::New(iso, ref));

  m_ctx* ctx = new m_ctx;
  ctx->ptr.Reset(iso, local_ctx);
  ctx->iso = iso;
  return ctx;
}

ContextPtr NewContext(IsolatePtr iso,
                      TemplatePtr global_template_ptr,
                      int ref) {
  Locker locker(iso);
  Isolate::Scope isolate_scope(iso);
  HandleScope handle_scope(iso);

  Local<ObjectTemplate> global_template;
  if (global_template_ptr != nullptr) {
    global_template = global_template_ptr->ptr->Get(iso).As<ObjectTemplate>();
  } else {
    global_template = ObjectTemplate::New(iso);
  }

  // For function callbacks we need a reference to the context, but because of
  // the complexities of C -> Go function pointers, we store a reference to the
  // context as a simple integer identifier; this can then be used on the Go
  // side to lookup the context in the context registry. We use slot 1 as slot 0
  // has special meaning for the Chrome debugger.
  Local<Context> local_ctx =
      newContextWithExtensions(iso, global_template, MaybeLocal<Value>());
  local_ctx->SetEmbedderData(1, Integer::New(iso, ref));

  m_ctx* ctx = new m_ctx;
  ctx->ptr.Reset(iso, local_ctx);
  ctx->iso = iso;
  return ctx;
}

// IsolateInternalContextValueCount returns the number of m_value wrappers
// tracked against the isolate's internal context (iso->GetData(0)). Values
// created via NewValue(iso, ...) — including those a FunctionTemplate callback
// builds for its return value — land here and live until IsolateDispose.
// Test-only observability for the callback-return-value leak regression.
int IsolateInternalContextValueCount(IsolatePtr iso) {
  return isolateInternalContext(iso)->vals.size();
}

int ContextRetainedValueCount(ContextPtr ctx) {
  return ctx->vals.size();
}

// ContextInUse reports whether a C frame on the stack is working in the
// context — an entry into it, or a Go callback it dispatched. Freeing it then
// would leave that frame writing through a deleted m_ctx and releasing deleted
// values on its way out; an embedder that tears contexts down from inside
// script (a frame whose element was removed) asks this first.
int ContextInUse(ContextPtr ctx) {
  return ctx != nullptr && ctx->use_depth > 0;
}

void ContextFree(ContextPtr ctx) {
  if (ctx == nullptr) {
    return;
  }
  if (ctx->filed != nullptr) {
    *ctx->filed = nullptr;
    ctx->filed = nullptr;
  }
  for (auto& slot : ctx->recent) {
    if (slot.ctx != nullptr) {
      slot.ctx->filed = nullptr;
      slot.ctx = nullptr;
    }
  }
  ctx->ptr.Reset();

  for (m_value* value = ctx->vals.head; value != nullptr;) {
    m_value* next = value->next;
    value->ptr.Reset();
    delete value;
    value = next;
  }
  ctx->vals.head = nullptr;
  ctx->vals.count = 0;

  for (m_unboundScript* us : ctx->unboundScripts) {
    us->ptr.Reset();
    delete us;
  }

  for (auto& record : ctx->moduleRecords) {
    record.second.Reset();
  }
  ctx->moduleRecords.clear();
  for (auto& failed : ctx->moduleCompileErrors) {
    failed.second.Reset();
  }
  ctx->moduleCompileErrors.clear();
  for (auto& pending : ctx->pendingImports) {
    pending.second.Reset();
  }
  ctx->pendingImports.clear();

  // Freed from inside a frame still working in it: that frame writes through
  // the struct on its way out, so it outlives the free until the frame leaves.
  if (ctx->use_depth > 0) {
    ctx->freed = true;
    return;
  }
  contextDelete(ctx);
}


// ContextResumeDynamicImport settles an import() whose resolver answered with
// a ticket, the way the host hook would have: the registry key imports and
// evaluates from a microtask, and an error rejects from one. The caller runs
// the checkpoint. err_msg nullptr means key names the module.
void ContextResumeDynamicImport(ContextPtr ctx, long long ticket,
                                const char* key, int err_kind,
                                const char* err_msg) {
  LOCAL_CONTEXT(ctx);
  auto found = ctx->pendingImports.find(ticket);
  if (found == ctx->pendingImports.end()) {
    return;
  }
  Local<Promise::Resolver> resolver = found->second.Get(iso);
  found->second.Reset();
  ctx->pendingImports.erase(found);
  Local<Value> error;
  if (err_msg == nullptr && ctx->modules.find(key) == ctx->modules.end() &&
      ctx->moduleRecords.find(key) == ctx->moduleRecords.end()) {
    std::string missing = "Failed to fetch dynamically imported module: ";
    missing += key;
    error = Exception::TypeError(
        String::NewFromUtf8(iso, missing.c_str(), NewStringType::kNormal)
            .ToLocalChecked());
  } else if (err_msg != nullptr) {
    Local<String> msg =
        String::NewFromUtf8(iso, err_msg, NewStringType::kNormal)
            .ToLocalChecked();
    switch (err_kind) {
      case 1:
        error = Exception::TypeError(msg);
        break;
      case 2:
        error = Exception::SyntaxError(msg);
        break;
      default:
        error = Exception::Error(msg);
    }
  }
  if (!error.IsEmpty()) {
    deferDynamicImportFailure(local_ctx, resolver, error);
    return;
  }
  Local<String> key_str;
  if (String::NewFromUtf8(iso, key, NewStringType::kNormal).ToLocal(&key_str)) {
    deferDynamicImport(local_ctx, resolver, key_str);
  }
}

RtnValue RunScript(ContextPtr ctx,
                   const char* source,
                   int source_len,
                   const char* origin) {
  return RunScriptAt(ctx, source, source_len, origin, 0, 0);
}

RtnValue RunScriptAt(ContextPtr ctx,
                     const char* source,
                     int source_len,
                     const char* origin,
                     int line_offset,
                     int column_offset) {
  LOCAL_CONTEXT(ctx);

  RtnValue rtn = {};

  // By length: a script's text may hold U+0000, which a C string would end
  // at — and the script would then fail to parse, or run truncated.
  MaybeLocal<String> maybeSrc =
      String::NewFromUtf8(iso, source, NewStringType::kNormal, source_len);
  MaybeLocal<String> maybeOgn =
      String::NewFromUtf8(iso, origin, NewStringType::kNormal);
  Local<String> src, ogn;
  if (!maybeSrc.ToLocal(&src) || !maybeOgn.ToLocal(&ogn)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }

  ScriptOrigin script_origin(ogn, line_offset, column_offset);
  Local<Script> script;
  if (!Script::Compile(local_ctx, src, &script_origin).ToLocal(&script)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  Local<Value> result;
  if (!script->Run(local_ctx).ToLocal(&result)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(iso, result);

  rtn.value = tracked_value(ctx, val);
  return rtn;
}

// RunBuiltinScript is RunScript for the embedder's own code: compiled as
// IsolateCompileBuiltinScript compiles, bound to ctx and run, keeping no
// handle to the script.
RtnValue RunBuiltinScript(ContextPtr ctx, const char* source, int source_len) {
  LOCAL_CONTEXT(ctx);

  RtnValue rtn = {};
  Local<String> src;
  if (!String::NewFromUtf8(iso, source, NewStringType::kNormal, source_len)
           .ToLocal(&src)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  Local<UnboundScript> unbound;
  if (!debug::CompileInspectorScript(iso, src).ToLocal(&unbound)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  Local<Value> result;
  if (!unbound->BindToCurrentContext()->Run(local_ctx).ToLocal(&result)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(iso, result);

  rtn.value = tracked_value(ctx, val);
  return rtn;
}

/********** UnboundScript & ScriptCompilerCachedData **********/

ScriptCompilerCachedData* UnboundScriptCreateCodeCache(
    IsolatePtr iso,
    UnboundScriptPtr us_ptr) {
  ISOLATE_SCOPE(iso);

  Local<UnboundScript> unbound_script = us_ptr->ptr.Get(iso);

  ScriptCompiler::CachedData* cached_data =
      ScriptCompiler::CreateCodeCache(unbound_script);

  ScriptCompilerCachedData* cd = new ScriptCompilerCachedData;
  cd->ptr = cached_data;
  cd->data = cached_data->data;
  cd->length = cached_data->length;
  cd->rejected = cached_data->rejected;
  return cd;
}

void ScriptCompilerCachedDataDelete(ScriptCompilerCachedData* cached_data) {
  delete cached_data->ptr;
  delete cached_data;
}

// This can only run in contexts that belong to the same isolate
// the script was compiled in
RtnValue UnboundScriptRun(ContextPtr ctx, UnboundScriptPtr us_ptr) {
  LOCAL_CONTEXT(ctx)

  RtnValue rtn = {};

  Local<UnboundScript> unbound_script = us_ptr->ptr.Get(iso);

  Local<Script> script = unbound_script->BindToCurrentContext();
  Local<Value> result;
  if (!script->Run(local_ctx).ToLocal(&result)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(iso, result);

  rtn.value = tracked_value(ctx, val);
  return rtn;
}

RtnValue JSONParse(ContextPtr ctx, const char* str) {
  LOCAL_CONTEXT(ctx);
  RtnValue rtn = {};

  Local<String> v8Str;
  if (!String::NewFromUtf8(iso, str, NewStringType::kNormal).ToLocal(&v8Str)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
  }

  Local<Value> result;
  if (!JSON::Parse(local_ctx, v8Str).ToLocal(&result)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(iso, result);

  rtn.value = tracked_value(ctx, val);
  return rtn;
}

const char* JSONStringify(ContextPtr ctx, ValuePtr val) {
  Isolate* iso;
  Local<Context> local_ctx;

  if (ctx != nullptr) {
    iso = ctx->iso;
  } else {
    iso = val->iso;
  }

  Locker locker(iso);
  Isolate::Scope isolate_scope(iso);
  HandleScope handle_scope(iso);

  if (ctx != nullptr) {
    local_ctx = ctx->ptr.Get(iso);
  } else {
    if (val->ctx != nullptr) {
      local_ctx = val->ctx->ptr.Get(iso);
    } else {
      m_ctx* ctx = isolateInternalContext(iso);
      local_ctx = ctx->ptr.Get(iso);
    }
  }

  Context::Scope context_scope(local_ctx);

  Local<String> str;
  if (!JSON::Stringify(local_ctx, val->ptr.Get(iso)).ToLocal(&str)) {
    return nullptr;
  }
  String::Utf8Value json(iso, str);
  return CopyString(json);
}

void ValueRelease(ValuePtr ptr) {
  if (ptr == nullptr) {
    return;
  }

  if (ptr->id != 0 && ptr->ctx != nullptr) {
    ptr->ctx->vals.remove(ptr);
  }
  ptr->ptr.Reset();
  delete ptr;
}

// Two contexts may reach into each other's objects exactly when they carry the
// same security token. Without one, V8's default access check fires on any
// cross-context property access through a global proxy and the read throws "no
// access" — which is what a browser wants for a cross-origin frame, and exactly
// what it must not do for a same-origin one.
//
// The token is any value; identity is what is compared. An embedder that wants
// two contexts same-origin reads one's token and sets it on the other.
void ContextSetSecurityToken(ContextPtr ctx, ValuePtr token_ptr) {
  LOCAL_CONTEXT(ctx);
  if (token_ptr == nullptr) {
    local_ctx->UseDefaultSecurityToken();
    return;
  }
  local_ctx->SetSecurityToken(token_ptr->ptr.Get(iso));
}

// ContextSetCrossOriginHook stores the function a refused access to another
// context's global proxy is answered by, when this context is the one
// accessing it. See ObjectTemplateSetCrossOriginHandler.
void ContextSetCrossOriginHook(ContextPtr ctx, ValuePtr fn_ptr) {
  LOCAL_CONTEXT(ctx);
  if (fn_ptr == nullptr) {
    local_ctx->SetEmbedderData(kCrossOriginHookSlot, Undefined(iso));
    return;
  }
  local_ctx->SetEmbedderData(kCrossOriginHookSlot, fn_ptr->ptr.Get(iso));
}

void ContextSetImportMetaInitializer(ContextPtr ctx, ValuePtr fn_ptr) {
  LOCAL_CONTEXT(ctx);
  if (fn_ptr == nullptr) {
    ctx->importMetaInit.Reset();
    return;
  }
  Local<Value> fn = fn_ptr->ptr.Get(iso);
  if (!fn->IsFunction()) {
    ctx->importMetaInit.Reset();
    return;
  }
  ctx->importMetaInit.Reset(iso, fn.As<Function>());
}

void ContextAllowCodeGeneration(ContextPtr ctx,
                                int allow,
                                const char* message) {
  LOCAL_CONTEXT(ctx);
  local_ctx->AllowCodeGenerationFromStrings(allow != 0);
  if (allow == 0 && message != nullptr) {
    local_ctx->SetErrorMessageForCodeGenerationFromStrings(
        String::NewFromUtf8(iso, message).ToLocalChecked());
  }
}

ValuePtr ContextSecurityToken(ContextPtr ctx) {
  LOCAL_CONTEXT(ctx);
  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(iso, local_ctx->GetSecurityToken());
  return tracked_value(ctx, val);
}

ValuePtr ContextTakeException(ContextPtr ctx) {
  LOCAL_CONTEXT(ctx);
  m_ctx* ictx = isolateInternalContext(iso);
  if (ictx == nullptr || ictx->lastException.IsEmpty()) {
    return nullptr;
  }
  Local<Value> exception = ictx->lastException.Get(iso);
  ictx->lastException.Reset();
  // An error the embedder's own compile raised belongs to the internal
  // context; handing it to a page would hand the page that realm.
  if (exception->IsObject() && ictx != ctx) {
    Local<Context> creation;
    if (exception.As<Object>()->GetCreationContext(iso).ToLocal(&creation) &&
        creation == ictx->ptr.Get(iso)) {
      return nullptr;
    }
  }
  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(iso, exception);
  return tracked_value(ctx, val);
}

ValuePtr ContextGlobal(ContextPtr ctx) {
  LOCAL_CONTEXT(ctx);
  m_value* val = new m_value;
  val->id = 0;

  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(
      iso, local_ctx->Global());

  return tracked_value(ctx, val);
}

/********** Value **********/

#define LOCAL_VALUE(val)                   \
  Isolate* iso = val->iso;                 \
  IsolateEntry iso_entry(iso);             \
  HandleScope handle_scope(iso);           \
  TryCatch try_catch(iso);                 \
  m_ctx* ctx = val->ctx;                   \
  Local<Context> local_ctx;                \
  if (ctx != nullptr) {                    \
    local_ctx = ctx->ptr.Get(iso);         \
  } else {                                 \
    ctx = isolateInternalContext(iso);     \
    local_ctx = ctx->ptr.Get(iso);         \
  }                                        \
  ContextUse ctx_use(ctx);                 \
  Context::Scope context_scope(local_ctx); \
  Local<Value> value = val->ptr.Get(iso);

ValuePtr NewValueInteger(IsolatePtr iso, int32_t v) {
  ISOLATE_SCOPE_INTERNAL_CONTEXT(iso);
  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(
      iso, Integer::New(iso, v));
  return tracked_value(ctx, val);
}

ValuePtr NewValueIntegerFromUnsigned(IsolatePtr iso, uint32_t v) {
  ISOLATE_SCOPE_INTERNAL_CONTEXT(iso);
  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(
      iso, Integer::NewFromUnsigned(iso, v));
  return tracked_value(ctx, val);
}

RtnValue NewValueString(IsolatePtr iso, const char* v, int v_length) {
  ISOLATE_SCOPE_INTERNAL_CONTEXT(iso);
  TryCatch try_catch(iso);
  RtnValue rtn = {};
  Local<String> str;
  if (!String::NewFromUtf8(iso, v, NewStringType::kNormal, v_length)
           .ToLocal(&str)) {
    rtn.error = ExceptionError(try_catch, iso, ctx->ptr.Get(iso));
    return rtn;
  }
  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(iso, str);
  rtn.value = tracked_value(ctx, val);
  return rtn;
}

// GoExternalOneByteResource is the V8 String backing for memory owned by
// the Go runtime. The class holds only a pointer + length into the Go
// []byte and a pin id — it does NOT copy the data. The Go side keeps the
// underlying slice alive (pinned in a process-global map keyed by pin_id)
// until V8 disposes the resource. V8 calls Dispose() when the wrapping
// String is collected, which deletes this resource via the default
// implementation; ~GoExternalOneByteResource then notifies Go through the
// cgo-exported goReleaseExternalString to drop the pin.
//
// Constraints:
//   - data must point to ASCII / Latin-1 (one byte per code point); V8
//     reads it as raw one-byte content, no UTF-8 decoding.
//   - data must not be modified or relocated for the lifetime of the
//     resource. Go heap allocations are stable (Go GC does not compact),
//     so as long as the pin keeps a Go reference alive this holds.
class GoExternalOneByteResource
    : public String::ExternalOneByteStringResource {
 public:
  GoExternalOneByteResource(const char* data, size_t length, uint64_t pin_id)
      : data_(data), length_(length), pin_id_(pin_id) {}
  ~GoExternalOneByteResource() override {
    goReleaseExternalString(pin_id_);
  }
  const char* data() const override { return data_; }
  size_t length() const override { return length_; }

 private:
  const char* data_;
  size_t length_;
  uint64_t pin_id_;
};

RtnValue NewExternalOneByteString(IsolatePtr iso,
                                   const char* v,
                                   int v_length,
                                   uint64_t pin_id) {
  ISOLATE_SCOPE_INTERNAL_CONTEXT(iso);
  TryCatch try_catch(iso);
  RtnValue rtn = {};
  // V8 takes ownership of the resource and deletes it via Dispose() when
  // the wrapping String becomes unreachable. On the failure path V8 has
  // not taken ownership, so we delete it ourselves.
  GoExternalOneByteResource* res =
      new GoExternalOneByteResource(v, static_cast<size_t>(v_length), pin_id);
  Local<String> str;
  if (!String::NewExternalOneByte(iso, res).ToLocal(&str)) {
    delete res;
    rtn.error = ExceptionError(try_catch, iso, ctx->ptr.Get(iso));
    return rtn;
  }
  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(iso, str);
  rtn.value = tracked_value(ctx, val);
  return rtn;
}

ValuePtr NewValueNull(IsolatePtr iso) {
  ISOLATE_SCOPE_INTERNAL_CONTEXT(iso);
  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(iso, Null(iso));
  return tracked_value(ctx, val);
}

ValuePtr NewValueUndefined(IsolatePtr iso) {
  ISOLATE_SCOPE_INTERNAL_CONTEXT(iso);
  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr =
      Global<Value>(iso, Undefined(iso));
  return tracked_value(ctx, val);
}

ValuePtr NewValueBoolean(IsolatePtr iso, int v) {
  ISOLATE_SCOPE_INTERNAL_CONTEXT(iso);
  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(
      iso, Boolean::New(iso, v));
  return tracked_value(ctx, val);
}

ValuePtr NewValueNumber(IsolatePtr iso, double v) {
  ISOLATE_SCOPE_INTERNAL_CONTEXT(iso);
  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(
      iso, Number::New(iso, v));
  return tracked_value(ctx, val);
}

ValuePtr NewValueBigInt(IsolatePtr iso, int64_t v) {
  ISOLATE_SCOPE_INTERNAL_CONTEXT(iso);
  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(
      iso, BigInt::New(iso, v));
  return tracked_value(ctx, val);
}

ValuePtr NewValueBigIntFromUnsigned(IsolatePtr iso, uint64_t v) {
  ISOLATE_SCOPE_INTERNAL_CONTEXT(iso);
  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(
      iso, BigInt::NewFromUnsigned(iso, v));
  return tracked_value(ctx, val);
}

RtnValue NewValueBigIntFromWords(IsolatePtr iso,
                                 int sign_bit,
                                 int word_count,
                                 const uint64_t* words) {
  ISOLATE_SCOPE_INTERNAL_CONTEXT(iso);
  TryCatch try_catch(iso);
  Local<Context> local_ctx = ctx->ptr.Get(iso);

  RtnValue rtn = {};
  Local<BigInt> bigint;
  if (!BigInt::NewFromWords(local_ctx, sign_bit, word_count, words)
           .ToLocal(&bigint)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(iso, bigint);
  rtn.value = tracked_value(ctx, val);
  return rtn;
}

const uint32_t* ValueToArrayIndex(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  Local<Uint32> array_index;
  if (!value->ToArrayIndex(local_ctx).ToLocal(&array_index)) {
    return nullptr;
  }

  uint32_t* idx = (uint32_t*)malloc(sizeof(uint32_t));
  *idx = array_index->Value();
  return idx;
}

int ValueToBoolean(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->BooleanValue(iso);
}

int32_t ValueToInt32(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->Int32Value(local_ctx).FromMaybe(0);
}

int64_t ValueToInteger(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IntegerValue(local_ctx).FromMaybe(0);
}

double ValueToNumber(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->NumberValue(local_ctx).FromMaybe(
      std::numeric_limits<double>::quiet_NaN());
}

RtnString ValueToDetailString(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  RtnString rtn = {0};
  Local<String> str;
  if (!value->ToDetailString(local_ctx).ToLocal(&str)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  String::Utf8Value ds(iso, str);
  rtn.data = CopyString(ds);
  rtn.length = ds.length();
  return rtn;
}

// oneByteInto writes str to buf when it is a one-byte string of ASCII that
// fits, which is most strings a page hands a binding, and answers its length;
// -1 leaves the caller to V8's transcoder.
static inline int oneByteInto(Isolate* iso,
                              Local<String> str,
                              char* buf,
                              int cap) {
  int len = str->Length();
  if (len > cap || !str->IsOneByte()) {
    return -1;
  }
  str->WriteOneByteV2(iso, 0, len, reinterpret_cast<uint8_t*>(buf));
  uint8_t high = 0;
  for (int i = 0; i < len; i++) {
    high |= static_cast<uint8_t>(buf[i]);
  }
  return high < 0x80 ? len : -1;
}

ValueNote ValueDescribe(ValuePtr ptr) {
  Isolate* iso = ptr->iso;
  ISOLATE_SCOPE(iso);
  ValueNote note = {0, 0};
  Local<Value> value = ptr->ptr.Get(iso);
  if (!value.IsEmpty()) {
    describe(value, &note);
  }
  return note;
}

RtnString ValueToString(ValuePtr ptr, char* buf, int cap) {
  LOCAL_VALUE(ptr);
  RtnString rtn = {0};
  if (value->IsString()) {
    int n = oneByteInto(iso, value.As<String>(), buf, cap);
    if (n >= 0) {
      rtn.data = buf;
      rtn.length = n;
      return rtn;
    }
  }
  // String::Utf8Value will result in an empty string if conversion to a string
  // fails
  // TODO: Consider propagating the JS error. A fallback value could be returned
  // in Value.String()
  String::Utf8Value src(iso, value);
  char* data = static_cast<char*>(malloc(src.length()));
  memcpy(data, *src, src.length());
  rtn.data = data;
  rtn.length = src.length();
  return rtn;
}

RtnString ValueToWTF8String(ValuePtr ptr, char* buf, int cap) {
  LOCAL_VALUE(ptr);
  RtnString rtn = {0};
  Local<String> str;
  if (!value->ToString(local_ctx).ToLocal(&str)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  int one = oneByteInto(iso, str, buf, cap);
  if (one >= 0) {
    rtn.data = buf;
    rtn.length = one;
    return rtn;
  }
  // Without kReplaceInvalidUtf8 an unpaired surrogate is written as its own
  // three-byte sequence (WTF-8), so the string round-trips exactly.
  size_t length = str->Utf8LengthV2(iso);
  char* data = static_cast<char*>(malloc(length + 1));
  size_t written = str->WriteUtf8V2(iso, data, length + 1,
                                    String::WriteFlags::kNullTerminate);
  rtn.data = data;
  rtn.length = written > 0 ? written - 1 : 0;
  return rtn;
}

RtnValue NewValueStringUTF16(IsolatePtr iso,
                             const uint16_t* v,
                             int v_length) {
  ISOLATE_SCOPE_INTERNAL_CONTEXT(iso);
  TryCatch try_catch(iso);
  RtnValue rtn = {};
  Local<String> str;
  if (!String::NewFromTwoByte(iso, v, NewStringType::kNormal, v_length)
           .ToLocal(&str)) {
    rtn.error = ExceptionError(try_catch, iso, ctx->ptr.Get(iso));
    return rtn;
  }
  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(iso, str);
  rtn.value = tracked_value(ctx, val);
  return rtn;
}

uint32_t ValueToUint32(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->Uint32Value(local_ctx).FromMaybe(0);
}

ValueBigInt ValueToBigInt(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  Local<BigInt> bint;
  if (!value->ToBigInt(local_ctx).ToLocal(&bint)) {
    return {nullptr, 0};
  }

  int word_count = bint->WordCount();
  int sign_bit = 0;
  uint64_t* words = (uint64_t*)malloc(sizeof(uint64_t) * word_count);
  bint->ToWordsArray(&sign_bit, &word_count, words);
  ValueBigInt rtn = {words, word_count, sign_bit};
  return rtn;
}

RtnValue ValueToObject(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  RtnValue rtn = {};
  Local<Object> obj;
  if (!value->ToObject(local_ctx).ToLocal(&obj)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  m_value* new_val = new m_value;
  new_val->id = 0;
  new_val->iso = iso;
  new_val->ctx = ctx;
  new_val->ptr = Global<Value>(iso, obj);
  rtn.value = tracked_value(ctx, new_val);
  return rtn;
}

int ValueSameValue(ValuePtr val1, ValuePtr val2) {
  Isolate* iso = val1->iso;
  ISOLATE_SCOPE(iso);
  Local<Value> value1 = val1->ptr.Get(iso);
  Local<Value> value2 = val2->ptr.Get(iso);

  return value1->SameValue(value2);
}

int ValueIdentityHash(ValuePtr val) {
  Isolate* iso = val->iso;
  ISOLATE_SCOPE(iso);
  Local<Value> value = val->ptr.Get(iso);
  if (!value->IsObject()) return 0;
  return Local<Object>::Cast(value)->GetIdentityHash();
}

int ValueIsUndefined(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsUndefined();
}

int ValueIsNull(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsNull();
}

int ValueIsNullOrUndefined(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsNullOrUndefined();
}

int ValueIsTrue(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsTrue();
}

int ValueIsFalse(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsFalse();
}

int ValueIsName(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsName();
}

int ValueIsString(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsString();
}

int ValueIsSymbol(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsSymbol();
}

int ValueIsFunction(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsFunction();
}

// The ref of the context an object was created in -- a function's realm --
// or 0 for a primitive, an object with no creation context, or a context
// v8go did not make.
int ValueCreationContextRef(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  if (!value->IsObject()) {
    return 0;
  }
  Local<Context> creation;
  if (!value.As<Object>()->GetCreationContext(iso).ToLocal(&creation)) {
    return 0;
  }
  if (creation->GetNumberOfEmbedderDataFields() <= 1) {
    return 0;
  }
  Local<Value> ref_val = creation->GetEmbedderData(1);
  if (ref_val.IsEmpty() || !ref_val->IsInt32()) {
    return 0;
  }
  return ref_val.As<Integer>()->Value();
}

int ValueIsObject(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsObject();
}

int ValueIsBigInt(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsBigInt();
}

int ValueIsBoolean(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsBoolean();
}

int ValueIsNumber(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsNumber();
}

int ValueIsExternal(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsExternal();
}

int ValueIsInt32(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsInt32();
}

int ValueIsUint32(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsUint32();
}

int ValueIsDate(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsDate();
}

int ValueIsArgumentsObject(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsArgumentsObject();
}

int ValueIsBigIntObject(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsBigIntObject();
}

int ValueIsNumberObject(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsNumberObject();
}

int ValueIsStringObject(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsStringObject();
}

int ValueIsSymbolObject(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsSymbolObject();
}

int ValueIsNativeError(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsNativeError();
}

int ValueIsRegExp(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsRegExp();
}

int ValueIsAsyncFunction(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsAsyncFunction();
}

int ValueIsGeneratorFunction(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsGeneratorFunction();
}

int ValueIsGeneratorObject(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsGeneratorObject();
}

int ValueIsPromise(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsPromise();
}

int ValueIsMap(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsMap();
}

int ValueIsSet(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsSet();
}

int ValueIsMapIterator(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsMapIterator();
}

int ValueIsSetIterator(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsSetIterator();
}

int ValueIsWeakMap(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsWeakMap();
}

int ValueIsWeakSet(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsWeakSet();
}

int ValueIsArray(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsArray();
}

int ValueIsArrayBuffer(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsArrayBuffer();
}

int ValueIsArrayBufferView(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsArrayBufferView();
}

int ValueIsTypedArray(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsTypedArray();
}

int ValueIsUint8Array(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsUint8Array();
}

int ValueIsUint8ClampedArray(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsUint8ClampedArray();
}

int ValueIsInt8Array(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsInt8Array();
}

int ValueIsUint16Array(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsUint16Array();
}

int ValueIsInt16Array(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsInt16Array();
}

int ValueIsUint32Array(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsUint32Array();
}

int ValueIsInt32Array(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsInt32Array();
}

int ValueIsFloat32Array(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsFloat32Array();
}

int ValueIsFloat64Array(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsFloat64Array();
}

int ValueIsBigInt64Array(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsBigInt64Array();
}

int ValueIsBigUint64Array(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsBigUint64Array();
}

int ValueIsDataView(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsDataView();
}

int ValueIsSharedArrayBuffer(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsSharedArrayBuffer();
}

int ValueIsProxy(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsProxy();
}

int ValueIsCodeLike(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsObject() && value.As<Object>()->IsCodeLike(iso);
}

int ValueIsWasmModuleObject(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsWasmModuleObject();
}

int ValueIsModuleNamespaceObject(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsModuleNamespaceObject();
}

/********** Object **********/

#define LOCAL_OBJECT(ptr) \
  LOCAL_VALUE(ptr)        \
  Local<Object> obj = value.As<Object>()

void ObjectSet(ValuePtr ptr, const char* key, ValuePtr prop_val) {
  LOCAL_OBJECT(ptr);
  Local<String> key_val =
      String::NewFromUtf8(iso, key, NewStringType::kNormal).ToLocalChecked();
  obj->Set(local_ctx, key_val, prop_val->ptr.Get(iso)).Check();
}

void ObjectSetIdx(ValuePtr ptr, uint32_t idx, ValuePtr prop_val) {
  LOCAL_OBJECT(ptr);
  obj->Set(local_ctx, idx, prop_val->ptr.Get(iso)).Check();
}

int ObjectSetInternalField(ValuePtr ptr, int idx, ValuePtr val_ptr) {
  LOCAL_OBJECT(ptr);
  m_value* prop_val = static_cast<m_value*>(val_ptr);

  if (idx >= obj->InternalFieldCount()) {
    return 0;
  }

  obj->SetInternalField(idx, prop_val->ptr.Get(iso));

  return 1;
}

int ObjectInternalFieldCount(ValuePtr ptr) {
  LOCAL_OBJECT(ptr);
  return obj->InternalFieldCount();
}

// A property keyed by a Value rather than a string: a Symbol, in practice.
// Symbol.for(...) keys are what the engine hangs its per-object slots on --
// getOwnPropertyNames does not list them and a page cannot guess them.
void ObjectSetValueKey(ValuePtr ptr, ValuePtr key_ptr, ValuePtr prop_val) {
  LOCAL_OBJECT(ptr);
  Local<Value> key_val = key_ptr->ptr.Get(iso);
  obj->Set(local_ctx, key_val, prop_val->ptr.Get(iso)).Check();
}

RtnValue ObjectGetValueKey(ValuePtr ptr, ValuePtr key_ptr) {
  LOCAL_OBJECT(ptr);
  RtnValue rtn = {};
  Local<Value> key_val = key_ptr->ptr.Get(iso);
  Local<Value> result;
  if (!obj->Get(local_ctx, key_val).ToLocal(&result)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  m_value* new_val = new m_value;
  new_val->id = 0;
  new_val->iso = iso;
  new_val->ctx = ctx;
  new_val->ptr = Global<Value>(iso, result);
  rtn.value = tracked_value(ctx, new_val);
  describe(result, &rtn.note);
  return rtn;
}

// ObjectKeyIsTrue is whether the property keyed by |key_ptr| is `true`: a flag
// read without a handle for it. A read that throws answers no.
int ObjectKeyIsTrue(ValuePtr ptr, ValuePtr key_ptr) {
  LOCAL_OBJECT(ptr);
  Local<Value> result;
  return obj->Get(local_ctx, key_ptr->ptr.Get(iso)).ToLocal(&result) &&
         result->IsTrue();
}

// A property keyed by a v8::Private: invisible to script entirely -- not
// listed by Reflect.ownKeys or getOwnPropertySymbols, not reachable by any
// key a script can build, not seen by a Proxy trap. Private::ForApi answers
// the same private for the same name everywhere in the isolate, so an
// embedder names its slot by a string and never holds a handle to it.
void ObjectSetPrivate(ValuePtr ptr, const char* name, ValuePtr prop_val) {
  LOCAL_OBJECT(ptr);
  Local<String> name_val =
      String::NewFromUtf8(iso, name, NewStringType::kNormal).ToLocalChecked();
  Local<Private> key = Private::ForApi(iso, name_val);
  obj->SetPrivate(local_ctx, key, prop_val->ptr.Get(iso)).Check();
}

RtnValue ObjectGetPrivate(ValuePtr ptr, const char* name) {
  LOCAL_OBJECT(ptr);
  RtnValue rtn = {};
  Local<String> name_val =
      String::NewFromUtf8(iso, name, NewStringType::kNormal).ToLocalChecked();
  Local<Private> key = Private::ForApi(iso, name_val);
  Local<Value> result;
  if (!obj->GetPrivate(local_ctx, key).ToLocal(&result)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  m_value* new_val = new m_value;
  new_val->id = 0;
  new_val->iso = iso;
  new_val->ctx = ctx;
  new_val->ptr = Global<Value>(iso, result);
  rtn.value = tracked_value(ctx, new_val);
  describe(result, &rtn.note);
  return rtn;
}

void ObjectDeletePrivate(ValuePtr ptr, const char* name) {
  LOCAL_OBJECT(ptr);
  Local<String> name_val =
      String::NewFromUtf8(iso, name, NewStringType::kNormal).ToLocalChecked();
  Local<Private> key = Private::ForApi(iso, name_val);
  obj->DeletePrivate(local_ctx, key).Check();
}

// A private symbol as a VALUE, for script the embedder writes: `obj[key]`
// with it reads and writes a property no page script can list, name or
// reach -- getOwnPropertySymbols, Reflect.ownKeys and a Proxy's ownKeys all
// skip it, and Symbol.for never answers it. It is the same private
// ObjectSetPrivate keys by name (Private::ForApi), so the embedder's Go side
// and its scripts agree on one slot. V8 reads a private as a Name throughout
// (Object::GetPrivate is Get with the key cast to a Value); what it does not
// do is walk the prototype chain for one, so a private-keyed property is
// found on the object that owns it and nowhere else.
//
// The embedder's script must not hand the value to page script: anyone
// holding it can use it.
static Local<Value> PrivateAsValue(Isolate* iso, Local<String> name) {
  Local<Private> key = Private::ForApi(iso, name);
  return key.As<Value>();
}

ValuePtr ContextPrivateSymbol(ContextPtr ctx, const char* name) {
  LOCAL_CONTEXT(ctx);
  Local<String> name_val =
      String::NewFromUtf8(iso, name, NewStringType::kNormal).ToLocalChecked();
  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(iso, PrivateAsValue(iso, name_val));
  return tracked_value(ctx, val);
}

// mint(name) is ContextPrivateSymbol(name). mint(description, true) is a
// FRESH private symbol, Private::New: the private counterpart of
// Symbol(description), unique per call and collected like any other value.
static void MintPrivateSymbol(const FunctionCallbackInfo<Value>& info) {
  if (info.Length() < 1 || !info[0]->IsString()) {
    return;
  }
  Isolate* iso = info.GetIsolate();
  Local<String> name = info[0].As<String>();
  if (info.Length() > 1 && info[1]->IsTrue()) {
    info.GetReturnValue().Set(Private::New(iso, name).As<Value>());
    return;
  }
  info.GetReturnValue().Set(PrivateAsValue(iso, name));
}

// A function of this context that answers the private symbol for a string,
// as ContextPrivateSymbol does -- or, with a second argument true, a fresh
// one -- all in C++, no crossing into Go. The embedder hands it to its own
// scripts only.
RtnValue ContextPrivateSymbolFunction(ContextPtr ctx) {
  LOCAL_CONTEXT(ctx);
  RtnValue rtn = {};
  Local<Function> fn;
  if (!Function::New(local_ctx, MintPrivateSymbol, Local<Value>(), 1,
                     ConstructorBehavior::kThrow)
           .ToLocal(&fn)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(iso, fn);
  rtn.value = tracked_value(ctx, val);
  return rtn;
}

// clone(object) is a shallow copy of it under the same hidden class: what the
// embedder's script makes once -- its own accessors and private keys and all --
// and then again for the price of the copy.
static void CloneObject(const FunctionCallbackInfo<Value>& info) {
  if (info.Length() < 1 || !info[0]->IsObject() || info[0]->IsProxy()) {
    return;
  }
  info.GetReturnValue().Set(info[0].As<Object>()->Clone(info.GetIsolate()));
}

// A function of this context that is CloneObject, all in C++, for the
// embedder's own scripts.
RtnValue ContextCloneFunction(ContextPtr ctx) {
  LOCAL_CONTEXT(ctx);
  RtnValue rtn = {};
  Local<Function> fn;
  if (!Function::New(local_ctx, CloneObject, Local<Value>(), 1,
                     ConstructorBehavior::kThrow)
           .ToLocal(&fn)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(iso, fn);
  rtn.value = tracked_value(ctx, val);
  return rtn;
}

RtnValue ObjectGet(ValuePtr ptr, const char* key) {
  LOCAL_OBJECT(ptr);
  RtnValue rtn = {};

  Local<String> key_val;
  if (!String::NewFromUtf8(iso, key, NewStringType::kNormal)
           .ToLocal(&key_val)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  Local<Value> result;
  if (!obj->Get(local_ctx, key_val).ToLocal(&result)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  m_value* new_val = new m_value;
  new_val->id = 0;
  new_val->iso = iso;
  new_val->ctx = ctx;
  new_val->ptr =
      Global<Value>(iso, result);

  rtn.value = tracked_value(ctx, new_val);
  describe(result, &rtn.note);
  return rtn;
}

ValuePtr ObjectGetInternalField(ValuePtr ptr, int idx) {
  LOCAL_OBJECT(ptr);

  if (idx >= obj->InternalFieldCount()) {
    return nullptr;
  }

  // V8 14.x: GetInternalField returns Local<Data> (base class of Value)
  // since internal fields can hold arbitrary embedder data. v8go only sets
  // Values via ObjectSetInternalField, so the downcast is safe here.
  Local<Value> result = obj->GetInternalField(idx).As<Value>();

  m_value* new_val = new m_value;
  new_val->id = 0;
  new_val->iso = iso;
  new_val->ctx = ctx;
  new_val->ptr =
      Global<Value>(iso, result);

  return tracked_value(ctx, new_val);
}

RtnValue ObjectGetIdx(ValuePtr ptr, uint32_t idx) {
  LOCAL_OBJECT(ptr);
  RtnValue rtn = {};

  Local<Value> result;
  if (!obj->Get(local_ctx, idx).ToLocal(&result)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  m_value* new_val = new m_value;
  new_val->id = 0;
  new_val->iso = iso;
  new_val->ctx = ctx;
  new_val->ptr =
      Global<Value>(iso, result);

  rtn.value = tracked_value(ctx, new_val);
  describe(result, &rtn.note);
  return rtn;
}

int ObjectHas(ValuePtr ptr, const char* key) {
  LOCAL_OBJECT(ptr);
  Local<String> key_val =
      String::NewFromUtf8(iso, key, NewStringType::kNormal).ToLocalChecked();
  return obj->Has(local_ctx, key_val).FromMaybe(false);
}

int ObjectHasIdx(ValuePtr ptr, uint32_t idx) {
  LOCAL_OBJECT(ptr);
  return obj->Has(local_ctx, idx).FromMaybe(false);
}

int ObjectHasRealNamedProperty(ValuePtr ptr, const char* key) {
  LOCAL_OBJECT(ptr);
  Local<String> key_val =
      String::NewFromUtf8(iso, key, NewStringType::kNormal).ToLocalChecked();
  return obj->HasRealNamedProperty(local_ctx, key_val).FromMaybe(false);
}

int ObjectHasRealIndexedProperty(ValuePtr ptr, uint32_t idx) {
  LOCAL_OBJECT(ptr);
  return obj->HasRealIndexedProperty(local_ctx, idx).FromMaybe(false);
}

int ObjectDelete(ValuePtr ptr, const char* key) {
  LOCAL_OBJECT(ptr);
  Local<String> key_val =
      String::NewFromUtf8(iso, key, NewStringType::kNormal).ToLocalChecked();
  return obj->Delete(local_ctx, key_val).FromMaybe(false);
}

int ObjectDeleteIdx(ValuePtr ptr, uint32_t idx) {
  LOCAL_OBJECT(ptr);
  return obj->Delete(local_ctx, idx).FromMaybe(false);
}

/********** Promise **********/

RtnValue NewPromiseResolver(ContextPtr ctx) {
  LOCAL_CONTEXT(ctx);
  RtnValue rtn = {};
  Local<Promise::Resolver> resolver;
  if (!Promise::Resolver::New(local_ctx).ToLocal(&resolver)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(iso, resolver);
  rtn.value = tracked_value(ctx, val);
  return rtn;
}

ValuePtr PromiseResolverGetPromise(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  Local<Promise::Resolver> resolver = value.As<Promise::Resolver>();
  Local<Promise> promise = resolver->GetPromise();
  m_value* promise_val = new m_value;
  promise_val->id = 0;
  promise_val->iso = iso;
  promise_val->ctx = ctx;
  promise_val->ptr =
      Global<Value>(iso, promise);
  return tracked_value(ctx, promise_val);
}

int PromiseResolverResolve(ValuePtr ptr, ValuePtr resolve_val) {
  LOCAL_VALUE(ptr);
  Local<Promise::Resolver> resolver = value.As<Promise::Resolver>();
  return resolver->Resolve(local_ctx, resolve_val->ptr.Get(iso)).FromMaybe(false);
}

int PromiseResolverReject(ValuePtr ptr, ValuePtr reject_val) {
  LOCAL_VALUE(ptr);
  Local<Promise::Resolver> resolver = value.As<Promise::Resolver>();
  return resolver->Reject(local_ctx, reject_val->ptr.Get(iso)).FromMaybe(false);
}

int PromiseState(ValuePtr ptr) {
  LOCAL_VALUE(ptr)
  Local<Promise> promise = value.As<Promise>();
  return promise->State();
}

RtnValue PromiseThen(ValuePtr ptr, int callback_ref) {
  LOCAL_VALUE(ptr)
  RtnValue rtn = {};
  Local<Promise> promise = value.As<Promise>();
  Local<Integer> cbData = Integer::New(iso, callback_ref);
  Local<Function> func;
  if (!Function::New(local_ctx, FunctionTemplateCallback, cbData)
           .ToLocal(&func)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  Local<Promise> result;
  if (!promise->Then(local_ctx, func).ToLocal(&result)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  m_value* result_val = new m_value;
  result_val->id = 0;
  result_val->iso = iso;
  result_val->ctx = ctx;
  result_val->ptr =
      Global<Value>(iso, result);
  rtn.value = tracked_value(ctx, result_val);
  return rtn;
}

RtnValue PromiseThen2(ValuePtr ptr, int on_fulfilled_ref, int on_rejected_ref) {
  LOCAL_VALUE(ptr)
  RtnValue rtn = {};
  Local<Promise> promise = value.As<Promise>();
  Local<Integer> onFulfilledData = Integer::New(iso, on_fulfilled_ref);
  Local<Function> onFulfilledFunc;
  if (!Function::New(local_ctx, FunctionTemplateCallback, onFulfilledData)
           .ToLocal(&onFulfilledFunc)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  Local<Integer> onRejectedData = Integer::New(iso, on_rejected_ref);
  Local<Function> onRejectedFunc;
  if (!Function::New(local_ctx, FunctionTemplateCallback, onRejectedData)
           .ToLocal(&onRejectedFunc)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  Local<Promise> result;
  if (!promise->Then(local_ctx, onFulfilledFunc, onRejectedFunc)
           .ToLocal(&result)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  m_value* result_val = new m_value;
  result_val->id = 0;
  result_val->iso = iso;
  result_val->ctx = ctx;
  result_val->ptr =
      Global<Value>(iso, result);
  rtn.value = tracked_value(ctx, result_val);
  return rtn;
}

RtnValue PromiseCatch(ValuePtr ptr, int callback_ref) {
  LOCAL_VALUE(ptr)
  RtnValue rtn = {};
  Local<Promise> promise = value.As<Promise>();
  Local<Integer> cbData = Integer::New(iso, callback_ref);
  Local<Function> func;
  if (!Function::New(local_ctx, FunctionTemplateCallback, cbData)
           .ToLocal(&func)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  Local<Promise> result;
  if (!promise->Catch(local_ctx, func).ToLocal(&result)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  m_value* result_val = new m_value;
  result_val->id = 0;
  result_val->iso = iso;
  result_val->ctx = ctx;
  result_val->ptr =
      Global<Value>(iso, result);
  rtn.value = tracked_value(ctx, result_val);
  return rtn;
}

ValuePtr PromiseResult(ValuePtr ptr) {
  LOCAL_VALUE(ptr)
  Local<Promise> promise = value.As<Promise>();
  Local<Value> result = promise->Result();
  m_value* result_val = new m_value;
  result_val->id = 0;
  result_val->iso = iso;
  result_val->ctx = ctx;
  result_val->ptr =
      Global<Value>(iso, result);
  return tracked_value(ctx, result_val);
}

/********** Function **********/

static void buildCallArguments(Isolate* iso,
                               Local<Value>* argv,
                               int argc,
                               ValuePtr args[]) {
  for (int i = 0; i < argc; i++) {
    argv[i] = args[i]->ptr.Get(iso);
  }
}

RtnValue FunctionCall(ValuePtr ptr, ValuePtr recv, int argc, ValuePtr args[]) {
  LOCAL_VALUE(ptr)

  RtnValue rtn = {};
  Local<Function> fn = Local<Function>::Cast(value);
  Local<Value> argv[argc];
  buildCallArguments(iso, argv, argc, args);

  Local<Value> local_recv = recv->ptr.Get(iso);

  Local<Value> result;
  if (!fn->Call(local_ctx, local_recv, argc, argv).ToLocal(&result)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  m_value* rtnval = new m_value;
  rtnval->id = 0;
  rtnval->iso = iso;
  rtnval->ctx = ctx;
  rtnval->ptr = Global<Value>(iso, result);
  rtn.value = tracked_value(ctx, rtnval);
  describe(result, &rtn.note);
  return rtn;
}

// FunctionCallBrief is FunctionCall for a caller that wants no more of the
// result than what it is: no handle is made for it.
RtnValue FunctionCallBrief(ValuePtr ptr,
                           ValuePtr recv,
                           int argc,
                           ValuePtr args[]) {
  LOCAL_VALUE(ptr)

  RtnValue rtn = {};
  Local<Function> fn = Local<Function>::Cast(value);
  Local<Value> argv[argc];
  buildCallArguments(iso, argv, argc, args);
  Local<Value> result;
  if (!fn->Call(local_ctx, recv->ptr.Get(iso), argc, argv).ToLocal(&result)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  describe(result, &rtn.note);
  return rtn;
}

// FunctionCallInCreationContext is FunctionCall with the function's own
// context entered for the call: V8's entered context is then the callback's
// realm, which is HTML's entry realm for a callback ("prepare to run a
// callback"), where FunctionCall leaves it the realm of whoever holds the
// handle. A microtask the call runs still reports its own.
RtnValue FunctionCallInCreationContext(ValuePtr ptr,
                                       ValuePtr recv,
                                       int argc,
                                       ValuePtr args[]) {
  LOCAL_VALUE(ptr)

  RtnValue rtn = {};
  Local<Function> fn = Local<Function>::Cast(value);
  Local<Value> argv[argc];
  buildCallArguments(iso, argv, argc, args);

  Local<Value> local_recv = recv->ptr.Get(iso);

  Local<Context> creation;
  m_ctx* creation_ctx = nullptr;
  if (fn->GetCreationContext(iso).ToLocal(&creation) &&
      creation->GetNumberOfEmbedderDataFields() > 1) {
    Local<Value> ref_val = creation->GetEmbedderData(1);
    if (!ref_val.IsEmpty() && ref_val->IsInt32()) {
      creation_ctx = contextOf(iso, ref_val.As<Integer>()->Value());
    }
  }
  if (creation_ctx == nullptr) {
    creation = local_ctx;
  }
  ContextUse creation_use(creation_ctx);
  Context::Scope creation_scope(creation);

  Local<Value> result;
  if (!fn->Call(creation, local_recv, argc, argv).ToLocal(&result)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  m_value* rtnval = new m_value;
  rtnval->id = 0;
  rtnval->iso = iso;
  rtnval->ctx = ctx;
  rtnval->ptr = Global<Value>(iso, result);
  rtn.value = tracked_value(ctx, rtnval);
  describe(result, &rtn.note);
  return rtn;
}

RtnValue FunctionNewInstance(ValuePtr ptr, int argc, ValuePtr args[]) {
  LOCAL_VALUE(ptr)
  RtnValue rtn = {};
  Local<Function> fn = Local<Function>::Cast(value);
  Local<Value> argv[argc];
  buildCallArguments(iso, argv, argc, args);
  Local<Object> result;
  if (!fn->NewInstance(local_ctx, argc, argv).ToLocal(&result)) {
    rtn.error = ExceptionError(try_catch, iso, local_ctx);
    return rtn;
  }
  m_value* rtnval = new m_value;
  rtnval->id = 0;
  rtnval->iso = iso;
  rtnval->ctx = ctx;
  rtnval->ptr = Global<Value>(iso, result);
  rtn.value = tracked_value(ctx, rtnval);
  describe(result, &rtn.note);
  return rtn;
}

ValuePtr FunctionSourceMapUrl(ValuePtr ptr) {
  LOCAL_VALUE(ptr)
  Local<Function> fn = Local<Function>::Cast(value);
  Local<Value> result = fn->GetScriptOrigin().SourceMapUrl().As<Value>();
  m_value* rtnval = new m_value;
  rtnval->id = 0;
  rtnval->iso = iso;
  rtnval->ctx = ctx;
  rtnval->ptr = Global<Value>(iso, result);
  return tracked_value(ctx, rtnval);
}

int FunctionScriptId(ValuePtr ptr) {
  LOCAL_VALUE(ptr)
  return Local<Function>::Cast(value)->ScriptId();
}

void FunctionSetName(ValuePtr ptr, const char* name, int len) {
  LOCAL_VALUE(ptr)
  Local<Function> fn = Local<Function>::Cast(value);
  Local<String> str =
      String::NewFromUtf8(iso, name, NewStringType::kNormal, len)
          .ToLocalChecked();
  fn->SetName(str);
}

/********** v8::V8 **********/

int SandboxEnabled() {
#ifdef V8_ENABLE_SANDBOX
  return 1;
#else
  return 0;
#endif
}

int SandboxState() {
#ifdef V8_ENABLE_SANDBOX
  return V8::IsSandboxConfiguredSecurely() ? 1 : 0;
#else
  return -1;
#endif
}

const char* Version() {
  return V8::GetVersion();
}

void SetFlags(const char* flags) {
  V8::SetFlagsFromString(flags);
}

// The ref of the context the embedder last entered, or of the context a
// running microtask belongs to -- whose code is running, as the embedder
// sees it, including after an `await`, where nothing the embedder entered is
// on the stack any more. 0 with no context entered, or for a context v8go
// did not make.
int IsolateEnteredOrMicrotaskContextRef(IsolatePtr iso) {
  ISOLATE_SCOPE(iso);
  if (!iso->InContext()) {
    return 0;
  }
  Local<Context> context = iso->GetEnteredOrMicrotaskContext();
  if (context.IsEmpty()) {
    return 0;
  }
  Local<Value> ref_val = context->GetEmbedderData(1);
  if (ref_val.IsEmpty() || !ref_val->IsInt32()) {
    return 0;
  }
  return ref_val.As<Integer>()->Value();
}

int IsolateIncumbentContextRef(IsolatePtr iso) {
  ISOLATE_SCOPE(iso);
  if (!iso->InContext()) {
    return 0;
  }
  Local<Context> context = iso->GetIncumbentContext();
  if (context.IsEmpty()) {
    return 0;
  }
  Local<Value> ref_val = context->GetEmbedderData(1);
  if (ref_val.IsEmpty() || !ref_val->IsInt32()) {
    return 0;
  }
  return ref_val.As<Integer>()->Value();
}

// Runs one foreground task the platform holds for this isolate, if any:
// what V8's own background work — asynchronous WebAssembly compilation,
// streaming, GC finalisation callbacks — posts back to the isolate's thread.
// Nothing in V8 runs these on its own; an embedder that never pumps sees
// WebAssembly.instantiate's promise stay pending forever. Returns 1 when a
// task ran, so the caller can loop until the queue is empty.
int IsolatePumpMessageLoop(IsolatePtr iso) {
  ISOLATE_SCOPE(iso);
  return platform::PumpMessageLoop(default_platform.get(), iso,
                                   platform::MessageLoopBehavior::kDoNotWait)
             ? 1
             : 0;
}

/********** SharedArrayBuffer & BackingStore ***********/

struct v8BackingStore {
  v8BackingStore(std::shared_ptr<v8::BackingStore>&& ptr)
      : backing_store{ptr} {}
  std::shared_ptr<v8::BackingStore> backing_store;
};

BackingStorePtr SharedArrayBufferGetBackingStore(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  auto buffer = Local<SharedArrayBuffer>::Cast(value);
  auto backing_store = buffer->GetBackingStore();
  auto proxy = new v8BackingStore(std::move(backing_store));
  return proxy;
}

BackingStorePtr ArrayBufferGetBackingStore(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  auto buffer = Local<ArrayBuffer>::Cast(value);
  auto backing_store = buffer->GetBackingStore();
  auto proxy = new v8BackingStore(std::move(backing_store));
  return proxy;
}

BackingStorePtr TypedArrayGetBuffer(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  auto view = Local<TypedArray>::Cast(value);
  auto backing_store = view->Buffer()->GetBackingStore();
  auto proxy = new v8BackingStore(std::move(backing_store));
  return proxy;
}

size_t TypedArrayByteOffset(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  auto view = Local<TypedArray>::Cast(value);
  return view->ByteOffset();
}

size_t TypedArrayByteLength(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  auto view = Local<TypedArray>::Cast(value);
  return view->ByteLength();
}

// V8 14.7 dropped the ArrayBuffer::New(data, len, kInternalized) overload, so
// we allocate via ArrayBuffer::New(iso, byte_length) (V8-owned memory) and copy
// the bytes into the freshly created buffer's Data(). The caller's buffer may
// be freed as soon as this returns. A Context::Scope is required because
// ArrayBuffer::New builds a JS object (it looks up the native context for the
// initial map / prototype), unlike Integer/String::New.
ValuePtr NewArrayBuffer(IsolatePtr iso, void* data, int length) {
  ISOLATE_SCOPE(iso);
  m_ctx* ctx = isolateInternalContext(iso);
  Context::Scope context_scope(ctx->ptr.Get(iso));
  Local<ArrayBuffer> buffer = ArrayBuffer::New(iso, static_cast<size_t>(length));
  if (length > 0) {
    std::memcpy(buffer->Data(), data, static_cast<size_t>(length));
  }
  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(iso, buffer);
  return tracked_value(ctx, val);
}

// A SharedArrayBuffer in ctx's isolate over a backing store taken from
// another isolate's buffer: the two then address the same bytes, which is
// what posting shared memory to a worker means. The store's shared_ptr is
// copied, so the caller may release its proxy afterwards.
ValuePtr NewSharedArrayBufferFromBackingStore(ContextPtr ctx, BackingStorePtr store) {
  LOCAL_CONTEXT(ctx);
  Local<SharedArrayBuffer> buffer = SharedArrayBuffer::New(iso, store->backing_store);
  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(iso, buffer);
  return tracked_value(ctx, val);
}

/********** WebAssembly.Module ***********/

// A compiled module held apart from any context: the code a
// WebAssembly.Module stands for, which a module object in another context --
// or another isolate -- can be built over without compiling again. That is
// what posting a module means; a clone of the object would be a copy of
// nothing, since its state is not in its properties.
struct v8CompiledWasmModule {
  explicit v8CompiledWasmModule(CompiledWasmModule&& compiled)
      : module{std::move(compiled)} {}
  CompiledWasmModule module;
};

CompiledWasmModulePtr WasmModuleObjectGetCompiledModule(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  if (!value->IsWasmModuleObject()) {
    return nullptr;
  }
  return new v8CompiledWasmModule(
      value.As<WasmModuleObject>()->GetCompiledModule());
}

ValuePtr NewWasmModuleObjectFromCompiled(ContextPtr ctx,
                                         CompiledWasmModulePtr mod) {
  LOCAL_CONTEXT(ctx);
  Local<WasmModuleObject> module;
  if (!WasmModuleObject::FromCompiledModule(iso, mod->module)
           .ToLocal(&module)) {
    return nullptr;
  }
  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(iso, module);
  return tracked_value(ctx, val);
}

void CompiledWasmModuleRelease(CompiledWasmModulePtr mod) {
  delete mod;
}

/********** WebAssembly.Memory (shared) ***********/

// A shared WebAssembly.Memory posted to another isolate. Its buffer is a
// SharedArrayBuffer whose store can cross (v8BackingStore), but the Memory
// object around it cannot be built through the public API: only V8's own
// ValueDeserializer makes one (WasmMemoryObject::New), from the wire form
// its ValueSerializer writes -- the maximum, the address type and the
// buffer. So the Memory is serialized here with a delegate that hands the
// buffer's store out instead of an id into a table, and deserialized in the
// destination with one that hands the same store back.
namespace {

class WasmMemorySerializerDelegate : public ValueSerializer::Delegate {
 public:
  explicit WasmMemorySerializerDelegate(Isolate* iso) : iso_(iso) {}
  void ThrowDataCloneError(Local<String> message) override {
    iso_->ThrowException(Exception::Error(message));
  }
  Maybe<uint32_t> GetSharedArrayBufferId(
      Isolate* iso, Local<SharedArrayBuffer> buffer) override {
    auto backing = buffer->GetBackingStore();
    if (store && store != backing) {
      // One Memory has one buffer; anything else is not this wire form.
      return Nothing<uint32_t>();
    }
    store = std::move(backing);
    return Just<uint32_t>(0);
  }
  std::shared_ptr<v8::BackingStore> store;

 private:
  Isolate* iso_;
};

class WasmMemoryDeserializerDelegate : public ValueDeserializer::Delegate {
 public:
  explicit WasmMemoryDeserializerDelegate(std::shared_ptr<v8::BackingStore> s)
      : store(std::move(s)) {}
  MaybeLocal<SharedArrayBuffer> GetSharedArrayBufferFromId(
      Isolate* iso, uint32_t id) override {
    if (id != 0 || !store) {
      return MaybeLocal<SharedArrayBuffer>();
    }
    return SharedArrayBuffer::New(iso, store);
  }
  std::shared_ptr<v8::BackingStore> store;
};

}  // namespace

int ValueIsWasmMemoryObject(ValuePtr ptr) {
  LOCAL_VALUE(ptr);
  return value->IsWasmMemoryObject() ? 1 : 0;
}

// The wire form of a shared WebAssembly.Memory and its buffer's store; null
// (and nothing allocated) when the value is not a Memory or its buffer is not
// shared. *data is malloc'd and is the caller's to free().
BackingStorePtr WasmMemorySerialize(ValuePtr ptr, char** data, size_t* length) {
  *data = nullptr;
  *length = 0;
  LOCAL_VALUE(ptr);
  if (!value->IsWasmMemoryObject()) {
    return nullptr;
  }
  WasmMemorySerializerDelegate delegate(iso);
  ValueSerializer serializer(iso, &delegate);
  serializer.WriteHeader();
  if (!serializer.WriteValue(local_ctx, value).FromMaybe(false) ||
      !delegate.store) {
    return nullptr;
  }
  std::pair<uint8_t*, size_t> wire = serializer.Release();
  char* copy = static_cast<char*>(malloc(wire.second > 0 ? wire.second : 1));
  if (wire.second > 0) {
    std::memcpy(copy, wire.first, wire.second);
  }
  free(wire.first);
  *data = copy;
  *length = wire.second;
  return new v8BackingStore(std::move(delegate.store));
}

// A WebAssembly.Memory of ctx's realm from WasmMemorySerialize's wire form,
// its buffer a SharedArrayBuffer over store. null when the bytes do not make
// one.
ValuePtr WasmMemoryDeserialize(ContextPtr ctx, const char* data, size_t length,
                               BackingStorePtr store) {
  LOCAL_CONTEXT(ctx);
  if (store == nullptr) {
    return nullptr;
  }
  WasmMemoryDeserializerDelegate delegate(store->backing_store);
  ValueDeserializer deserializer(
      iso, reinterpret_cast<const uint8_t*>(data), length, &delegate);
  if (!deserializer.ReadHeader(local_ctx).FromMaybe(false)) {
    return nullptr;
  }
  Local<Value> result;
  if (!deserializer.ReadValue(local_ctx).ToLocal(&result) ||
      !result->IsWasmMemoryObject()) {
    return nullptr;
  }
  m_value* val = new m_value;
  val->id = 0;
  val->iso = iso;
  val->ctx = ctx;
  val->ptr = Global<Value>(iso, result);
  return tracked_value(ctx, val);
}

/********** Weak handles **********/

// A weak m_value: V8 may collect the object once nothing in JS reaches it,
// and when it does the first-pass weak callback resets the Global (which V8
// requires of it) and tells Go, by the m_value's address, so the embedder
// can drop its own bookkeeping and free the m_value. The callback runs on
// the isolate's thread inside the collection, so the Go side must not
// allocate V8 handles there; releasing the m_value (ValueRelease: an erase
// and a delete on an already-reset Global) is fine.
static void weakValueCallback(const WeakCallbackInfo<m_value>& info) {
  m_value* val = info.GetParameter();
  if (val == nullptr) {
    return;
  }
  val->ptr.Reset();
  goWeakCallback(static_cast<void*>(val));
}

void ValueSetWeak(ValuePtr ptr) {
  if (ptr == nullptr || ptr->ptr.IsEmpty()) {
    return;
  }
  ptr->ptr.SetWeak(ptr, weakValueCallback, WeakCallbackType::kParameter);
}

void ValueClearWeak(ValuePtr ptr) {
  if (ptr == nullptr || ptr->ptr.IsEmpty()) {
    return;
  }
  ptr->ptr.ClearWeak();
}

// A full garbage collection now (Mark-Compact), the way V8 answers a
// low-memory signal. What a test that asserts collection needs, without the
// --expose-gc flag and its `gc` global.
void IsolateLowMemoryNotification(IsolatePtr iso) {
  ISOLATE_SCOPE(iso);
  iso->LowMemoryNotification();
}

// The archive this binding links (deps/<os>_<arch>/libv8.a) is V8's monolith
// with PartitionAlloc as the process allocator: its shim defines malloc, free
// and operator new, so every native allocation in the process -- V8's zones,
// and whatever else is linked beside it -- comes from PartitionAlloc.
//
// PartitionAlloc does not give memory back on free. A freed slot stays in its
// thread's cache or its slot span, and an emptied span stays committed, until
// someone asks for a reclaim: in Chromium a timer in every process does
// (base::allocator's MemoryReclaimerSupport). A standalone embedder has no
// such timer, so without this call the process holds its allocator's
// high-water mark for life.
//
// The three entry points are declared here rather than included: the
// archive's headers for them are not shipped, and all three are plain
// external symbols. They are weak so that an archive built without the shim
// still links, and the call then answers 0.
extern "C++" {
namespace allocator_shim {
__attribute__((weak)) void EnablePartitionAllocMemoryReclaimer();
}
namespace partition_alloc {
class MemoryReclaimer {
 public:
  __attribute__((weak)) static MemoryReclaimer* Instance();
  __attribute__((weak)) void ReclaimFast();
  __attribute__((weak)) void ReclaimAll();
};
}  // namespace partition_alloc
}  // extern "C++"

int ReclaimMallocMemory(int aggressive) {
  if (&allocator_shim::EnablePartitionAllocMemoryReclaimer == nullptr ||
      &partition_alloc::MemoryReclaimer::Instance == nullptr) {
    return 0;
  }
  // Registering the malloc partitions with the reclaimer is once per
  // process; a second registration of the same partition is an error.
  static std::once_flag registered;
  std::call_once(registered,
                 [] { allocator_shim::EnablePartitionAllocMemoryReclaimer(); });
  partition_alloc::MemoryReclaimer* reclaimer =
      partition_alloc::MemoryReclaimer::Instance();
  if (aggressive) {
    reclaimer->ReclaimAll();
  } else {
    reclaimer->ReclaimFast();
  }
  return 1;
}

// WeakRef.deref() keeps its target alive until the end of the current job;
// the embedder marks that end by calling this, after each microtask
// checkpoint. An embedder that never does keeps every deref'd object alive
// for the life of the isolate, and a WeakRef is then a strong reference
// with extra steps.
void IsolateClearKeptObjects(IsolatePtr iso) {
  ISOLATE_SCOPE(iso);
  iso->ClearKeptObjects();
}

void BackingStoreRelease(BackingStorePtr ptr) {
  if (ptr == nullptr) {
    return;
  }
  ptr->backing_store.reset();
  delete ptr;
}

void* BackingStoreData(BackingStorePtr ptr) {
  if (ptr == nullptr) {
    return nullptr;
  }

  return ptr->backing_store->Data();
}

size_t BackingStoreByteLength(BackingStorePtr ptr) {
  if (ptr == nullptr) {
    return 0;
  }
  return ptr->backing_store->ByteLength();
}
}

// ---------------------------------------------------------------------------
// v8-inspector
//
// The inspector is compiled into libv8 already; what was missing was any way
// to reach it from Go. The shape follows the rest of this file: an opaque
// struct per object, a uintptr ref back into Go for callbacks, UTF-8 at the
// boundary in both directions.
//
// The one genuinely tricky piece is pausing. When the debugger hits a
// breakpoint, V8 does not return: it calls the client's runMessageLoopOnPause
// and expects the embedder to keep feeding it protocol messages ON THE SAME
// THREAD until one of them resumes execution. So the loop here calls back
// into Go once per tick, Go blocks on its message queue, dispatches whatever
// arrives back into the session (re-entrantly - that is the designed use),
// and quitMessageLoopOnPause flips the flag the loop is standing on.

namespace {

// viewToUtf8 converts a StringView's contents to UTF-8, whichever width the
// buffer is. An 8-bit view is Latin-1 by V8's convention, not UTF-8, so its
// high half encodes to two bytes.
std::string viewToUtf8(const v8_inspector::StringView& view) {
  std::string out;
  if (view.is8Bit()) {
    const uint8_t* chars = view.characters8();
    out.reserve(view.length());
    for (size_t i = 0; i < view.length(); i++) {
      uint8_t c = chars[i];
      if (c < 0x80) {
        out.push_back(static_cast<char>(c));
      } else {
        out.push_back(static_cast<char>(0xC0 | (c >> 6)));
        out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
      }
    }
    return out;
  }
  const uint16_t* chars = view.characters16();
  out.reserve(view.length());
  for (size_t i = 0; i < view.length(); i++) {
    uint32_t code = chars[i];
    if (code >= 0xD800 && code <= 0xDBFF && i + 1 < view.length() &&
        chars[i + 1] >= 0xDC00 && chars[i + 1] <= 0xDFFF) {
      code = 0x10000 + ((code - 0xD800) << 10) + (chars[i + 1] - 0xDC00);
      i++;
    }
    if (code < 0x80) {
      out.push_back(static_cast<char>(code));
    } else if (code < 0x800) {
      out.push_back(static_cast<char>(0xC0 | (code >> 6)));
      out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    } else if (code < 0x10000) {
      out.push_back(static_cast<char>(0xE0 | (code >> 12)));
      out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    } else {
      out.push_back(static_cast<char>(0xF0 | (code >> 18)));
      out.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    }
  }
  return out;
}

// utf8ToUtf16 is the other direction: the frontend's JSON arrives from Go as
// UTF-8 and the session wants a StringView, whose 8-bit flavour is Latin-1 -
// so anything beyond ASCII must go through the 16-bit one.
std::vector<uint16_t> utf8ToUtf16(const char* data, int length) {
  std::vector<uint16_t> out;
  out.reserve(length);
  for (int i = 0; i < length;) {
    uint8_t c = static_cast<uint8_t>(data[i]);
    uint32_t code = 0xFFFD;
    int size = 1;
    if (c < 0x80) {
      code = c;
    } else if ((c & 0xE0) == 0xC0 && i + 1 < length) {
      code = ((c & 0x1F) << 6) | (data[i + 1] & 0x3F);
      size = 2;
    } else if ((c & 0xF0) == 0xE0 && i + 2 < length) {
      code = ((c & 0x0F) << 12) | ((data[i + 1] & 0x3F) << 6) |
             (data[i + 2] & 0x3F);
      size = 3;
    } else if ((c & 0xF8) == 0xF0 && i + 3 < length) {
      code = ((c & 0x07) << 18) | ((data[i + 1] & 0x3F) << 12) |
             ((data[i + 2] & 0x3F) << 6) | (data[i + 3] & 0x3F);
      size = 4;
    }
    if (code >= 0x10000) {
      code -= 0x10000;
      out.push_back(static_cast<uint16_t>(0xD800 + (code >> 10)));
      out.push_back(static_cast<uint16_t>(0xDC00 + (code & 0x3FF)));
    } else {
      out.push_back(static_cast<uint16_t>(code));
    }
    i += size;
  }
  return out;
}

class InspectorGoClient;

}  // namespace

// m_inspector owns the V8Inspector and the client V8 calls back into. One per
// isolate is the arrangement; the context group id is fixed at 1 because a
// group is a frame tree and this embedder gives each context its own session.
struct m_inspector {
  Isolate* iso;
  uintptr_t ref;  // the Go handle callbacks identify themselves with
  std::unique_ptr<v8_inspector::V8InspectorClient> client;
  std::unique_ptr<v8_inspector::V8Inspector> inspector;
  bool paused = false;
};

namespace {

class InspectorGoClient : public v8_inspector::V8InspectorClient {
 public:
  explicit InspectorGoClient(m_inspector* owner) : owner_(owner) {}

  void runMessageLoopOnPause(int) override {
    owner_->paused = true;
    while (owner_->paused) {
      // Go blocks until the frontend sends something, dispatches it into the
      // session (on this thread, which is the rule), and returns. A resume or
      // step lands in quitMessageLoopOnPause below before the next tick.
      if (!goInspectorPauseTick(owner_->ref)) {
        break;  // the Go side is shutting the session down
      }
    }
    owner_->paused = false;
  }

  void quitMessageLoopOnPause() override { owner_->paused = false; }

  Local<Context> ensureDefaultContextInGroup(int) override {
    m_ctx* ctx = isolateInternalContext(owner_->iso);
    if (ctx == nullptr) {
      return Local<Context>();
    }
    return ctx->ptr.Get(owner_->iso);
  }

 private:
  m_inspector* owner_;
};

class InspectorGoChannel : public v8_inspector::V8Inspector::Channel {
 public:
  explicit InspectorGoChannel(uintptr_t ref) : ref_(ref) {}

  void sendResponse(
      int callId, std::unique_ptr<v8_inspector::StringBuffer> message) override {
    forward(callId, std::move(message));
  }
  void sendNotification(
      std::unique_ptr<v8_inspector::StringBuffer> message) override {
    forward(-1, std::move(message));
  }
  void flushProtocolNotifications() override {}

 private:
  void forward(int callId,
               std::unique_ptr<v8_inspector::StringBuffer> message) {
    std::string utf8 = viewToUtf8(message->string());
    goInspectorMessage(ref_, callId, const_cast<char*>(utf8.data()),
                       static_cast<int>(utf8.size()));
  }
  uintptr_t ref_;
};

}  // namespace

// m_inspectorSession is one protocol connection: the channel Go messages leave
// through and the session they arrive into.
struct m_inspectorSession {
  m_inspector* inspector;
  std::unique_ptr<InspectorGoChannel> channel;
  std::unique_ptr<v8_inspector::V8InspectorSession> session;
};

extern "C" {

InspectorPtr NewInspector(IsolatePtr iso, uintptr_t ref) {
  ISOLATE_SCOPE(iso);
  m_inspector* insp = new m_inspector;
  insp->iso = iso;
  insp->ref = ref;
  insp->client = std::make_unique<InspectorGoClient>(insp);
  insp->inspector = v8_inspector::V8Inspector::create(iso, insp->client.get());
  return insp;
}

void InspectorContextCreated(InspectorPtr insp, ContextPtr ctx) {
  ISOLATE_SCOPE(insp->iso);
  Local<Context> local = ctx->ptr.Get(insp->iso);
  v8_inspector::StringView name(reinterpret_cast<const uint8_t*>("page"), 4);
  insp->inspector->contextCreated(v8_inspector::V8ContextInfo(local, 1, name));
}

void InspectorContextDestroyed(InspectorPtr insp, ContextPtr ctx) {
  ISOLATE_SCOPE(insp->iso);
  insp->inspector->contextDestroyed(ctx->ptr.Get(insp->iso));
}

void InspectorDispose(InspectorPtr insp) {
  {
    ISOLATE_SCOPE(insp->iso);
    insp->inspector.reset();
    insp->client.reset();
  }
  delete insp;
}

InspectorSessionPtr InspectorConnect(InspectorPtr insp, uintptr_t ref) {
  ISOLATE_SCOPE(insp->iso);
  m_inspectorSession* s = new m_inspectorSession;
  s->inspector = insp;
  s->channel = std::make_unique<InspectorGoChannel>(ref);
  s->session = insp->inspector->connect(
      1, s->channel.get(), v8_inspector::StringView(),
      v8_inspector::V8Inspector::kFullyTrusted,
      v8_inspector::V8Inspector::kNotWaitingForDebugger);
  return s;
}

// PumpPlatformTasks runs the platform's queued foreground tasks for the
// isolate until there are none. Modern V8 defers several inspector commands
// through here — HeapProfiler.takeHeapSnapshot posts the snapshot as a task
// and answers only when it has run — and an embedder that never pumps sees
// those commands simply vanish: the enable round-trips, the snapshot never
// answers and never sends a chunk.
void PumpPlatformTasks(IsolatePtr iso) {
  ISOLATE_SCOPE(iso);
  while (platform::PumpMessageLoop(default_platform.get(), iso)) {
  }
}

void InspectorSessionDispatch(InspectorSessionPtr s, const char* message,
                              int length) {
  Isolate* iso = s->inspector->iso;
  ISOLATE_SCOPE(iso);
  std::vector<uint16_t> wide = utf8ToUtf16(message, length);
  s->session->dispatchProtocolMessage(
      v8_inspector::StringView(wide.data(), wide.size()));
  // Some commands answer through a platform task rather than synchronously -
  // HeapProfiler.takeHeapSnapshot posts the snapshot and responds only when
  // it has run. Nothing else in this embedder pumps the platform, so the
  // dispatch drains it before returning: the reply and its chunks arrive
  // through the channel like any synchronous answer.
  PumpPlatformTasks(iso);
}

void InspectorSessionDispose(InspectorSessionPtr s) {
  {
    ISOLATE_SCOPE(s->inspector->iso);
    s->session.reset();
    s->channel.reset();
  }
  delete s;
}

}  // extern "C"

/********** Startup snapshots **********/

// Every native function a snapshotted template can point at. V8 serialises a
// function pointer as its index in this list, so the list is the same for the
// creator and for every isolate made from its blob, and it is terminated by
// a zero.
static intptr_t* snapshotExternalReferences() {
  static intptr_t refs[] = {
      reinterpret_cast<intptr_t>(FunctionTemplateCallback),
      reinterpret_cast<intptr_t>(FastFunctionTemplateCallback),
      // Property interceptors (ObjectTemplateSetPropertyInterceptor).
      reinterpret_cast<intptr_t>(namedGetter),
      reinterpret_cast<intptr_t>(indexedGetter),
      reinterpret_cast<intptr_t>(namedSetter),
      reinterpret_cast<intptr_t>(indexedSetter),
      reinterpret_cast<intptr_t>(namedQuery),
      reinterpret_cast<intptr_t>(indexedQuery),
      reinterpret_cast<intptr_t>(namedDeleter),
      reinterpret_cast<intptr_t>(indexedDeleter),
      reinterpret_cast<intptr_t>(namedDefiner),
      reinterpret_cast<intptr_t>(indexedDefiner),
      reinterpret_cast<intptr_t>(namedDescriptor),
      reinterpret_cast<intptr_t>(indexedDescriptor),
      reinterpret_cast<intptr_t>(enumerator),
      // The cross-origin access check (ObjectTemplateSetCrossOriginHandler).
      reinterpret_cast<intptr_t>(denyCrossOriginAccess),
      reinterpret_cast<intptr_t>(xoNamedGetter),
      reinterpret_cast<intptr_t>(xoNamedSetter),
      reinterpret_cast<intptr_t>(xoNamedQuery),
      reinterpret_cast<intptr_t>(xoNamedDeleter),
      reinterpret_cast<intptr_t>(xoNamedDefiner),
      reinterpret_cast<intptr_t>(xoNamedDescriptor),
      reinterpret_cast<intptr_t>(xoKeys),
      reinterpret_cast<intptr_t>(xoIndexedGetter),
      reinterpret_cast<intptr_t>(xoIndexedSetter),
      reinterpret_cast<intptr_t>(xoIndexedQuery),
      reinterpret_cast<intptr_t>(xoIndexedDeleter),
      reinterpret_cast<intptr_t>(xoIndexedDefiner),
      reinterpret_cast<intptr_t>(xoIndexedDescriptor),
      // Functions made in a context, which a snapshotted context can hold.
      reinterpret_cast<intptr_t>(MintPrivateSymbol),
      reinterpret_cast<intptr_t>(importMetaResolve),
      reinterpret_cast<intptr_t>(CallAsFunctionTemplateCallback),
      // ObjectTemplateSetCrossOriginHandlerByToken's access check; after
      // these, so the indices of the entries above stay what older blobs recorded.
      reinterpret_cast<intptr_t>(tokenCrossOriginAccess),
      reinterpret_cast<intptr_t>(CloneObject),
      0};
  return refs;
}

// An internal field v8go writes holds a small integer (an embedder's key for
// the native object behind a wrapper), which V8's serialiser cannot tell
// from an aligned pointer and so hands here. It is carried as its four
// bytes and written back on deserialisation; anything else is left to V8.
static StartupData serializeInternalField(Local<Object> holder,
                                          int index,
                                          void* data) {
  Local<Data> field = holder->GetInternalField(index);
  if (!field.IsEmpty() && field->IsValue() && field.As<Value>()->IsInt32()) {
    int32_t v = field.As<Value>().As<Int32>()->Value();
    char* bytes = new char[sizeof(v)];
    memcpy(bytes, &v, sizeof(v));
    return StartupData{bytes, static_cast<int>(sizeof(v))};
  }
  return StartupData{nullptr, 0};
}

static void deserializeInternalField(Local<Object> holder,
                                     int index,
                                     StartupData payload,
                                     void* data) {
  if (payload.raw_size != sizeof(int32_t)) {
    return;
  }
  int32_t v;
  memcpy(&v, payload.data, sizeof(v));
  holder->SetInternalField(index, Integer::New(Isolate::GetCurrent(), v));
}

// The context's embedder data is v8go's own reference, rewritten when the
// context is deserialised; nothing of it is carried.
static StartupData serializeContextData(Local<Context> holder,
                                        int index,
                                        void* data) {
  return StartupData{nullptr, 0};
}

static std::unordered_map<Isolate*, SnapshotCreator*>& snapshotCreators() {
  static std::unordered_map<Isolate*, SnapshotCreator*> creators;
  return creators;
}

IsolatePtr NewSnapshotCreatorIsolate() {
  Isolate::CreateParams params;
  params.array_buffer_allocator = default_allocator;
  params.external_references = snapshotExternalReferences();
  SnapshotCreator* creator = new SnapshotCreator(params);
  Isolate* iso = creator->GetIsolate();
  // V8's creator enters its isolate on the thread that made it and stays
  // entered until it is deleted. A goroutine moves between threads from one
  // cgo call to the next, and that thread's record of its current isolate
  // was left naming the creator, freed with it: the next Isolate::Scope on
  // the thread, for any isolate, restored the freed one on its way out
  // (Isolate::Exit crashed). Every call enters it through its own scope, as
  // any isolate's are; SnapshotCreatorCreateBlob enters it again for the
  // creator's own exit when it is deleted.
  iso->Exit();
  snapshotCreators()[iso] = creator;
  finishIsolateInit(iso);
  return iso;
}

int SnapshotCreatorAddTemplate(IsolatePtr iso, TemplatePtr tmpl) {
  auto it = snapshotCreators().find(iso);
  if (it == snapshotCreators().end() || tmpl == nullptr) {
    return -1;
  }
  Locker locker(iso);
  Isolate::Scope isolate_scope(iso);
  HandleScope handle_scope(iso);
  return static_cast<int>(it->second->AddData(tmpl->ptr->Get(iso)));
}

int SnapshotCreatorAddContext(IsolatePtr iso, ContextPtr ctx) {
  auto it = snapshotCreators().find(iso);
  if (it == snapshotCreators().end() || ctx == nullptr) {
    return -1;
  }
  Locker locker(iso);
  Isolate::Scope isolate_scope(iso);
  HandleScope handle_scope(iso);
  return static_cast<int>(it->second->AddContext(
      ctx->ptr.Get(iso), SerializeInternalFieldsCallback(serializeInternalField),
      SerializeContextDataCallback(serializeContextData)));
}

// SnapshotCreatorCreateBlob cuts the blob and disposes of the creator and its
// isolate. The caller has released every handle it holds; the isolate's own
// internal context and any parked global proxy of this isolate go here. The
// bytes are malloc'd and the caller frees them.
char* SnapshotCreatorCreateBlob(IsolatePtr iso, int* size) {
  auto it = snapshotCreators().find(iso);
  if (it == snapshotCreators().end()) {
    return nullptr;
  }
  SnapshotCreator* creator = it->second;
  snapshotCreators().erase(it);
  StartupData blob;
  {
    Locker locker(iso);
    Isolate::Scope isolate_scope(iso);
    {
      HandleScope handle_scope(iso);
      m_ctx* internal = isolateInternalContext(iso);
      iso->SetData(0, nullptr);
      ContextFree(internal);
      auto& kept = keptGlobals();
      auto& owners = keptGlobalIsolates();
      for (auto k = kept.begin(); k != kept.end();) {
        auto owner = owners.find(k->first);
        if (owner == owners.end() || owner->second != iso) {
          ++k;
          continue;
        }
        owners.erase(owner);
        k->second.Reset();
        k = kept.erase(k);
      }
      // V8 wants a default context; an empty one keeps Context::New on the
      // snapshot's isolates what it always was.
      creator->SetDefaultContext(Context::New(iso));
    }
    blob = creator->CreateBlob(SnapshotCreator::FunctionCodeHandling::kKeep);
  }
  // The entry the creator's destructor exits (see NewSnapshotCreatorIsolate),
  // on this thread.
  iso->Enter();
  delete creator;
  if (blob.data == nullptr) {
    return nullptr;
  }
  char* out = static_cast<char*>(malloc(blob.raw_size));
  memcpy(out, blob.data, blob.raw_size);
  *size = blob.raw_size;
  delete[] blob.data;
  return out;
}

// NewIsolateFromSnapshot makes an isolate over a blob, which it copies and
// keeps for its life.
IsolatePtr NewIsolateFromSnapshot(const char* data, int size) {
  StartupData* blob = new StartupData;
  char* copy = new char[size];
  memcpy(copy, data, size);
  blob->data = copy;
  blob->raw_size = size;
  Isolate::CreateParams params;
  params.array_buffer_allocator = default_allocator;
  params.snapshot_blob = blob;
  params.external_references = snapshotExternalReferences();
  Isolate* iso = Isolate::New(params);
  finishIsolateInit(iso);
  return iso;
}

// NewIsolateFromSnapshotWithOptions makes an isolate over a blob the caller
// keeps alive, and unchanged, for the isolate's life (several isolates may
// share one), under the given resource constraints.
IsolatePtr NewIsolateFromSnapshotWithOptions(const char* data,
                                             int size,
                                             IsolateOptions opts) {
  StartupData* blob = new StartupData;
  blob->data = data;
  blob->raw_size = size;
  Isolate::CreateParams params;
  params.array_buffer_allocator = default_allocator;
  params.snapshot_blob = blob;
  params.external_references = snapshotExternalReferences();
  if (opts.max_old_space_bytes > 0) {
    params.constraints.set_max_old_generation_size_in_bytes(
        opts.max_old_space_bytes);
  }
  if (opts.initial_old_space_bytes > 0) {
    params.constraints.set_initial_old_generation_size_in_bytes(
        opts.initial_old_space_bytes);
  }
  if (opts.max_young_space_bytes > 0) {
    params.constraints.set_max_young_generation_size_in_bytes(
        opts.max_young_space_bytes);
  }
  // The StartupData itself is kept: V8 holds the pointer for the isolate's
  // life and reads contexts through it (Context::FromSnapshot).
  Isolate* iso = Isolate::New(params);
  finishIsolateInit(iso);
  return iso;
}

// IsolateSnapshotTemplate takes template index out of the snapshot. V8 hands
// each one out once; the caller keeps the handle for the isolate's life.
TemplatePtr IsolateSnapshotTemplate(IsolatePtr iso, int index, int function) {
  Locker locker(iso);
  Isolate::Scope isolate_scope(iso);
  HandleScope handle_scope(iso);
  Local<Template> tmpl;
  if (function) {
    Local<FunctionTemplate> fn;
    if (!iso->GetDataFromSnapshotOnce<FunctionTemplate>(index).ToLocal(&fn)) {
      return nullptr;
    }
    tmpl = fn;
  } else {
    Local<ObjectTemplate> obj;
    if (!iso->GetDataFromSnapshotOnce<ObjectTemplate>(index).ToLocal(&obj)) {
      return nullptr;
    }
    tmpl = obj;
  }
  m_template* ot = new m_template;
  ot->iso = iso;
  ot->ptr = new Persistent<Template>(iso, tmpl);
  return ot;
}

// NewContextFromSnapshot deserialises context index around the global proxy
// parked under adopt_from, when there is one.
ContextPtr NewContextFromSnapshot(IsolatePtr iso,
                                  int index,
                                  int ref,
                                  int adopt_from) {
  Locker locker(iso);
  Isolate::Scope isolate_scope(iso);
  HandleScope handle_scope(iso);

  MaybeLocal<Value> global_object;
  auto& kept = keptGlobals();
  auto it = kept.find(adopt_from);
  if (it != kept.end()) {
    if (!it->second.IsEmpty()) {
      global_object = MaybeLocal<Value>(it->second.Get(iso));
    }
    it->second.Reset();
    kept.erase(it);
    keptGlobalIsolates().erase(adopt_from);
  }
  Local<Context> local_ctx;
  if (!Context::FromSnapshot(
           iso, index,
           DeserializeInternalFieldsCallback(deserializeInternalField),
           nullptr, global_object)
           .ToLocal(&local_ctx)) {
    return nullptr;
  }
  local_ctx->SetEmbedderData(1, Integer::New(iso, ref));
  m_ctx* ctx = new m_ctx;
  ctx->ptr.Reset(iso, local_ctx);
  ctx->iso = iso;
  return ctx;
}
