// Copyright 2026 the v8go contributors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

package v8go

import (
	"encoding/binary"
	"errors"
	"sync"
)

// A recording kept across processes.
//
// An embedder that saves a snapshot blob to replay in a later process needs
// the recording beside it: a replay (BeginReplayFrom) checks every event
// against it. MarshalReplay keeps what a replay reads -- each event's kind
// and its identity hash -- and UnmarshalReplay gives back a Recording that
// can be replayed but not cut into a blob again (it has no templates).
//
// The identity hash names the event's call stack by file and line, so a
// saved recording is good only for the binary that made it: the embedder
// keys what it saves by its build, and a replay from another build fails
// at its first event rather than binding a callback to the wrong function.

const replayFormat = 1

// MarshalReplay serialises what a replay of r reads.
func (r *Recording) MarshalReplay() []byte {
	out := make([]byte, 0, 8+9*len(r.events))
	out = binary.LittleEndian.AppendUint32(out, replayFormat)
	out = binary.LittleEndian.AppendUint32(out, uint32(len(r.events)))
	for _, e := range r.events {
		var kind byte
		switch {
		case e.isTemplate:
			kind = 'T'
		case e.mutation:
			kind = 'M'
		default:
			kind = 'C'
		}
		out = append(out, kind)
		out = binary.LittleEndian.AppendUint64(out, e.key)
	}
	return out
}

// UnmarshalReplay is a Recording MarshalReplay made, for BeginReplayFrom.
func UnmarshalReplay(data []byte) (*Recording, error) {
	if len(data) < 8 || binary.LittleEndian.Uint32(data) != replayFormat {
		return nil, errors.New("v8go: not a saved recording")
	}
	n := int(binary.LittleEndian.Uint32(data[4:]))
	body := data[8:]
	if n < 0 || len(body) != 9*n {
		return nil, errors.New("v8go: a saved recording is truncated")
	}
	rec := &Recording{events: make([]templateEvent, n), Sites: make([]string, n)}
	for i := range rec.events {
		kind := body[9*i]
		key := binary.LittleEndian.Uint64(body[9*i+1:])
		if key == 0 || (kind != 'T' && kind != 'M' && kind != 'C') {
			return nil, errors.New("v8go: a saved recording has an unknown event")
		}
		rec.events[i] = templateEvent{site: "(saved)", isTemplate: kind == 'T', mutation: kind == 'M', key: key}
		rec.Sites[i] = string(kind) + " (saved)"
	}
	return rec, nil
}

// Events is how many events the recording holds.
func (r *Recording) Events() int { return len(r.events) }

var flagsSet struct {
	sync.Mutex
	list []string
}

// FlagsSet is every flag SetFlags was given in this process, in order: a
// snapshot blob is cut under the flags of its creator, and V8 refuses (or
// worse) one it reads under others.
func FlagsSet() []string {
	flagsSet.Lock()
	defer flagsSet.Unlock()
	return append([]string(nil), flagsSet.list...)
}
