package rtc

import (
	"context"
	"errors"
	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"testing"
	"time"
)

func TestCanceledJoinDoesNotStartNetwork(t *testing.T) {
	c, err := New(Options{H264Profile: "42001f"})
	if err != nil {
		t.Fatal(err)
	}
	ctx, cancel := context.WithCancel(context.Background())
	cancel()
	err = c.Join(ctx, cubee.SessionCredentials{LiveKitURL: "wss://fixture.invalid", Token: "fictional", Identity: "device:fixture", Room: "fixture", ExpiresAt: time.Now().Add(time.Minute).UTC().Format(time.RFC3339)})
	if !errors.Is(err, context.Canceled) || c.(*client).room != nil {
		t.Fatal("canceled join started a room")
	}
}
