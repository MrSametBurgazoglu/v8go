package v8go

import (
	"testing"
)

// A recording saved with MarshalReplay and read back replays as the
// original does, and still refuses a replay that differs.
func TestSnapshotSavedRecordingReplays(t *testing.T) {
	blob, rec, marks := recordVariants(t)
	saved, err := UnmarshalReplay(rec.MarshalReplay())
	if err != nil {
		t.Fatal(err)
	}
	if saved.Events() != rec.Events() || saved.Events() == 0 {
		t.Fatalf("saved %d events, recorded %d", saved.Events(), rec.Events())
	}
	SetSnapshotSiteRoots(buildVariantSurface)
	defer SetSnapshotSiteRoots()
	shared, err := NewStartupBlob(blob)
	if err != nil {
		t.Fatal(err)
	}
	defer shared.Free()
	iso, err := NewIsolateFromStartupBlob(shared, IsolateOptions{MaxOldSpaceBytes: 256 << 20})
	if err != nil {
		t.Fatal(err)
	}
	defer iso.Dispose()
	m := marks[1]
	table := NewCallbackTable()
	if err := iso.BeginReplayFrom(table, saved, m.from, m.to, m.first); err != nil {
		t.Fatal(err)
	}
	buildVariantSurface(iso, "frame", "salut", true)
	if err := iso.EndReplay(); err != nil {
		t.Fatalf("replay from the saved recording: %v", err)
	}
	ctx, err := NewContextFromSnapshotAt(iso, 1, 0)
	if err != nil {
		t.Fatal(err)
	}
	ctx.SetCallbackTable(table)
	got, err := ctx.RunScript(`[boot, who(), extra()].join('|')`, "a.js")
	if err != nil {
		t.Fatal(err)
	}
	if want := "salut!|frame|extra:frame"; got.String() != want {
		t.Errorf("restored: %q, want %q", got.String(), want)
	}
	ctx.Close()

	// Another value at the same sites is still refused.
	m = marks[0]
	if err := iso.BeginReplayFrom(NewCallbackTable(), saved, m.from, m.to, m.first); err != nil {
		t.Fatal(err)
	}
	buildVariantSurface(iso, "page", "bonjour", false)
	if err := iso.EndReplay(); err == nil {
		t.Error("a replay with another greeting matched the saved recording")
	}
}

func TestSnapshotSavedRecordingRefusesDamage(t *testing.T) {
	_, rec, _ := recordVariants(t)
	data := rec.MarshalReplay()
	if _, err := UnmarshalReplay(data[:len(data)-3]); err == nil {
		t.Error("a truncated recording was read")
	}
	bad := append([]byte(nil), data...)
	bad[8] = 'X'
	if _, err := UnmarshalReplay(bad); err == nil {
		t.Error("a recording with an unknown event kind was read")
	}
	if _, err := UnmarshalReplay([]byte("nope")); err == nil {
		t.Error("junk was read as a recording")
	}
}

func TestFlagsSetNamesWhatWasSet(t *testing.T) {
	before := len(FlagsSet())
	SetFlags("--no-expose-gc")
	got := FlagsSet()
	if len(got) != before+1 || got[len(got)-1] != "--no-expose-gc" {
		t.Errorf("FlagsSet after SetFlags: %v", got)
	}
}
