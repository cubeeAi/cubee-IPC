package media

import (
	"context"
	"errors"
	"io"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"sync"
	"syscall"
	"time"
)

type ProcessOptions struct {
	Executable, BoardConfig, SocketPath string
	Diagnostics                         io.Writer
}

// Process owns one camera child and one Unix connection. A single subscriber has
// a one-frame queue; overflow drops until a fresh IDR instead of retaining delay.
type Process struct {
	root       context.Context
	options    ProcessOptions
	operation  sync.Mutex
	mu         sync.Mutex
	command    *exec.Cmd
	cancel     context.CancelFunc
	connection net.Conn
	done       chan struct{}
	waitError  error
	active     bool
	stopping   bool
	profile    string
	subscriber chan Frame
	waitingKey bool
	idr        chan struct{}
	failures   chan error
}

func NewProcess(root context.Context, options ProcessOptions) (*Process, error) {
	if !filepath.IsAbs(options.Executable) || !filepath.IsAbs(options.BoardConfig) || !filepath.IsAbs(options.SocketPath) || len(options.SocketPath) > 100 {
		return nil, errors.New("media executable, board configuration and bounded Unix path must be absolute")
	}
	return &Process{root: root, options: options, idr: make(chan struct{}, 1), failures: make(chan error, 1)}, nil
}
func (p *Process) Running() bool        { p.mu.Lock(); defer p.mu.Unlock(); return p.active }
func (p *Process) Profile() string      { p.mu.Lock(); defer p.mu.Unlock(); return p.profile }
func (p *Process) Errors() <-chan error { return p.failures }
func (p *Process) RequestKeyframe() {
	select {
	case p.idr <- struct{}{}:
	default:
	}
}

func (p *Process) Start(ctx context.Context) error {
	p.operation.Lock()
	defer p.operation.Unlock()
	if p.Running() {
		return nil
	}
drainFailures:
	for {
		select {
		case <-p.failures:
		default:
			break drainFailures
		}
	}
	p.mu.Lock()
	hasChild := p.command != nil
	p.mu.Unlock()
	if hasChild {
		stopCtx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		err := p.stopLocked(stopCtx)
		cancel()
		if err != nil {
			return err
		}
	}
	if err := os.MkdirAll(filepath.Dir(p.options.SocketPath), 0700); err != nil {
		return errors.New("cannot create media socket directory")
	}
	if _, err := os.Lstat(p.options.SocketPath); err == nil || !errors.Is(err, os.ErrNotExist) {
		return errors.New("media socket path already exists or cannot be inspected")
	}
	life, cancel := context.WithCancel(p.root)
	command := exec.CommandContext(life, p.options.Executable, p.options.BoardConfig, p.options.SocketPath)
	// Camera never receives platform secrets. All MPP dependencies are linked.
	command.Env = []string{"PATH=/sbin:/bin:/usr/sbin:/usr/bin", "LANG=C"}
	command.Stdout = p.options.Diagnostics
	command.Stderr = p.options.Diagnostics
	command.SysProcAttr = &syscall.SysProcAttr{Setpgid: true, Pdeathsig: syscall.SIGTERM}
	command.Cancel = func() error { return command.Process.Signal(syscall.SIGTERM) }
	command.WaitDelay = 3 * time.Second
	if err := command.Start(); err != nil {
		cancel()
		return errors.New("cannot start media executable")
	}
	done := make(chan struct{})
	ready := make(chan struct{})
	startFailure := make(chan error, 1)
	p.mu.Lock()
	p.command = command
	p.cancel = cancel
	p.done = done
	p.waitError = nil
	p.stopping = false
	p.active = false
	p.profile = ""
	p.mu.Unlock()
	go func() {
		err := command.Wait()
		p.mu.Lock()
		p.waitError = err
		p.active = false
		if p.subscriber != nil {
			close(p.subscriber)
			p.subscriber = nil
		}
		connection := p.connection
		p.connection = nil
		report := !p.stopping
		p.mu.Unlock()
		if connection != nil {
			connection.Close()
		}
		close(done)
		if report {
			select {
			case p.failures <- errors.New("media child exited"):
			default:
			}
		}
	}()
	startup, cancelStartup := context.WithTimeout(ctx, 12*time.Second)
	defer cancelStartup()
	var connection net.Conn
	for {
		select {
		case <-startup.Done():
			cancel()
			return startup.Err()
		case <-done:
			cancel()
			return errors.New("media exited before becoming ready")
		default:
		}
		var err error
		connection, err = (&net.Dialer{Timeout: 100 * time.Millisecond}).DialContext(startup, "unix", p.options.SocketPath)
		if err == nil {
			break
		}
		timer := time.NewTimer(50 * time.Millisecond)
		select {
		case <-startup.Done():
			timer.Stop()
			cancel()
			return startup.Err()
		case <-done:
			timer.Stop()
			cancel()
			return errors.New("media exited before Unix connection")
		case <-timer.C:
		}
	}
	p.mu.Lock()
	p.connection = connection
	p.mu.Unlock()
	go p.readFrames(connection, done, ready, startFailure)
	go p.writeControls(connection, done)
	p.RequestKeyframe()
	select {
	case <-startup.Done():
		cancel()
		return startup.Err()
	case <-done:
		return errors.New("media exited before a complete keyframe")
	case err := <-startFailure:
		cancel()
		return err
	case <-ready:
		return nil
	}
}
func (p *Process) readFrames(connection net.Conn, done <-chan struct{}, ready chan<- struct{}, startup chan<- error) {
	initialized := false
	var last uint64
	for {
		f, err := ReadFrame(connection, 512*1024)
		if err == nil && (f.Kind != H264 || f.Flags & ^FlagKeyframe != 0 || f.Width != 1280 || f.Height != 720 || f.DurationUS == 0 || f.DurationUS > 1000000 || last != 0 && f.TimestampUS <= last) {
			err = errors.New("invalid camera frame metadata")
		}
		key, profile, decodeErr := false, "", error(nil)
		if err == nil {
			key, profile, decodeErr = InspectH264(f.Payload)
			err = decodeErr
		}
		if err == nil && key != (f.Flags&FlagKeyframe != 0) {
			err = errors.New("camera keyframe flag mismatch")
		}
		if err != nil {
			select {
			case startup <- errors.New("media frame stream failed validation or ended"):
			default:
			}
			p.mu.Lock()
			cancel := p.cancel
			current := p.connection == connection
			expected := p.stopping || !current
			p.mu.Unlock()
			if cancel != nil && !expected {
				cancel()
			}
			if !expected {
				select {
				case p.failures <- errors.New("camera frame stream ended"):
				default:
				}
			}
			return
		}
		last = f.TimestampUS
		p.mu.Lock()
		if p.connection != connection {
			p.mu.Unlock()
			return
		}
		if !initialized && key {
			p.active = true
			p.profile = profile
			initialized = true
			close(ready)
		}
		if p.subscriber != nil && initialized {
			if p.waitingKey && !key {
				p.mu.Unlock()
				continue
			}
			if key {
				p.waitingKey = false
			}
			select {
			case p.subscriber <- f:
			default:
				select {
				case <-p.subscriber:
				default:
				}
				p.waitingKey = true
				p.RequestKeyframe()
				if key {
					select {
					case p.subscriber <- f:
						p.waitingKey = false
					default:
					}
				}
			}
		}
		p.mu.Unlock()
		select {
		case <-done:
			return
		default:
		}
	}
}
func (p *Process) writeControls(connection net.Conn, done <-chan struct{}) {
	for {
		select {
		case <-done:
			return
		case <-p.idr:
			if err := connection.SetWriteDeadline(time.Now().Add(200 * time.Millisecond)); err != nil {
				return
			}
			if err := WriteFrame(connection, Frame{Kind: RequestKeyframe}); err != nil {
				return
			}
			timer := time.NewTimer(250 * time.Millisecond)
			select {
			case <-done:
				timer.Stop()
				return
			case <-timer.C:
			}
		}
	}
}
func (p *Process) Subscribe() (<-chan Frame, func(), error) {
	p.mu.Lock()
	defer p.mu.Unlock()
	if !p.active || p.subscriber != nil {
		return nil, nil, errors.New("camera unavailable or subscriber capacity exhausted")
	}
	channel := make(chan Frame, 1)
	p.subscriber = channel
	p.waitingKey = true
	p.RequestKeyframe()
	stop := func() {
		p.mu.Lock()
		defer p.mu.Unlock()
		if p.subscriber == channel {
			close(channel)
			p.subscriber = nil
		}
	}
	return channel, stop, nil
}
func (p *Process) Stop(ctx context.Context) error {
	p.operation.Lock()
	defer p.operation.Unlock()
	return p.stopLocked(ctx)
}
func (p *Process) stopLocked(ctx context.Context) error {
	p.mu.Lock()
	if p.command == nil {
		p.mu.Unlock()
		return nil
	}
	p.stopping = true
	p.active = false
	cancel := p.cancel
	done := p.done
	command := p.command
	connection := p.connection
	p.mu.Unlock()
	if err := command.Process.Signal(syscall.SIGTERM); err != nil && !errors.Is(err, os.ErrProcessDone) {
		return errors.New("cannot signal media process")
	}
	if connection != nil {
		connection.Close()
	}
	select {
	case <-done:
	case <-ctx.Done():
		command.Process.Kill()
		return ctx.Err()
	}
	p.mu.Lock()
	cancel()
	p.command = nil
	p.cancel = nil
	p.connection = nil
	err := p.waitError
	p.mu.Unlock()
	if err != nil && !(errors.Is(err, context.Canceled) && command.ProcessState != nil && command.ProcessState.ExitCode() == 0) {
		return errors.New("media did not exit cleanly")
	}
	return nil
}
