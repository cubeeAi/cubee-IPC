package media

import (
	"context"
	"net"
	"testing"
)

func TestOldConnectionCannotCancelReplacement(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	old, peer := net.Pipe()
	peer.Close()
	defer old.Close()
	current, currentPeer := net.Pipe()
	defer current.Close()
	defer currentPeer.Close()
	p := &Process{connection: current, cancel: cancel, failures: make(chan error, 1)}
	p.readFrames(old, make(chan struct{}), make(chan struct{}), make(chan error, 1))
	if ctx.Err() != nil || len(p.failures) != 0 {
		t.Fatal("late old reader canceled or reported failure for replacement")
	}
}
