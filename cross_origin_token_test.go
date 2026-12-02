package v8go_test

import (
	"testing"

	v8 "github.com/MrSametBurgazoglu/v8go"
)

// An ordinary object whose template checks access by security token is one
// object to every context: its own and any sharing its token read it as it
// is, any other has each access answered by its own cross-origin hook, and
// the answer follows the tokens as they change.
func TestCrossOriginHandlerByTokenFollowsTheSecurityTokens(t *testing.T) {
	t.Parallel()

	iso := v8.NewIsolate()
	defer iso.Dispose()

	tmpl := v8.NewObjectTemplate(iso)
	tmpl.SetCrossOriginHandlerByToken()
	tmpl.SetImmutableProto()
	owner := v8.NewContext(iso)
	defer owner.Close()
	reader := v8.NewContext(iso)
	defer reader.Close()

	obj, err := tmpl.NewInstance(owner)
	fatalIf(t, err)
	fatalIf(t, obj.Set("href", "secret"))
	fatalIf(t, owner.Global().Set("loc", obj))
	fatalIf(t, reader.Global().Set("loc", obj))

	hook, err := reader.RunScript(`(function (receiver, key, op, value) {
		if (op === 0) { return 'hook:' + String(key); }
		if (op === 4) { return []; }
		throw new Error('refused ' + op);
	})`, "hook.js")
	fatalIf(t, err)
	reader.SetCrossOriginHook(hook)

	// The owner reads its own object.
	got, err := owner.RunScript(`loc.href + ',' + (Object.getPrototypeOf(loc) !== null)`, "own.js")
	fatalIf(t, err)
	if got.String() != "secret,true" {
		t.Errorf("owner: got %q", got.String())
	}
	// Another token: the reader's hook, and a null prototype.
	got, err = reader.RunScript(`loc.href + ',' + Object.getPrototypeOf(loc)`, "far.js")
	fatalIf(t, err)
	if got.String() != "hook:href,null" {
		t.Errorf("reader, other token: got %q", got.String())
	}
	// One token: the object as it is.
	token := owner.SecurityToken()
	reader.SetSecurityToken(token)
	got, err = reader.RunScript(`loc.href`, "near.js")
	fatalIf(t, err)
	if got.String() != "secret" {
		t.Errorf("reader, same token: got %q", got.String())
	}
	// The owner moves to a token of its own: the reader is refused again.
	fresh, err := owner.RunScript(`({})`, "token.js")
	fatalIf(t, err)
	owner.SetSecurityToken(fresh)
	got, err = reader.RunScript(`loc.href`, "far2.js")
	fatalIf(t, err)
	if got.String() != "hook:href" {
		t.Errorf("reader after the owner's token changed: got %q", got.String())
	}
	got, err = owner.RunScript(`loc.href`, "own2.js")
	fatalIf(t, err)
	if got.String() != "secret" {
		t.Errorf("owner after its token changed: got %q", got.String())
	}
	// Immutable prototype, in the owner.
	got, err = owner.RunScript(`(function () {
		try { Object.setPrototypeOf(loc, {}); return 'set'; } catch (e) { return e.constructor.name; }
	})() + ',' + Reflect.setPrototypeOf(loc, Object.getPrototypeOf(loc))`, "proto.js")
	fatalIf(t, err)
	if got.String() != "TypeError,true" {
		t.Errorf("immutable prototype: got %q", got.String())
	}
}
