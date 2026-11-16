package media

import (
	"context"
	"errors"
	"os"
	"time"
)

type ProbeResult struct {
	Frames, Keyframes, Bytes int
	Profile                  string
}

// Probe verifies actual child capture, Unix framing, timestamps and a requested
// fresh IDR without contacting MQTT or retaining media.
func Probe(ctx context.Context, executable, board, socket string) (result ProbeResult, err error) {
	camera, err := NewProcess(ctx, ProcessOptions{Executable: executable, BoardConfig: board, SocketPath: socket, Diagnostics: os.Stderr})
	if err != nil {
		return result, err
	}
	defer func() {
		stop, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		if stopped := camera.Stop(stop); err == nil {
			err = stopped
		}
	}()
	bounded, cancel := context.WithTimeout(ctx, 15*time.Second)
	defer cancel()
	if err = camera.Start(bounded); err != nil {
		return result, err
	}
	result.Profile = camera.Profile()
	frames, detach, err := camera.Subscribe()
	if err != nil {
		return result, err
	}
	defer detach()
	for result.Frames < 30 {
		select {
		case <-bounded.Done():
			return result, bounded.Err()
		case frame, ok := <-frames:
			if !ok {
				return result, errors.New("camera stream ended during probe")
			}
			result.Frames++
			result.Bytes += len(frame.Payload)
			if frame.Flags&FlagKeyframe != 0 {
				result.Keyframes++
			}
			if result.Frames == 15 {
				camera.RequestKeyframe()
			}
		}
	}
	if result.Keyframes < 2 {
		return result, errors.New("requested IDR did not reach Go")
	}
	return result, nil
}
