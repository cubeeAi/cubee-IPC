// 本文件验证直播准备期的并行、取消和收口，无需真实摄像头或 LiveKit。
package device

import (
	"context"
	"errors"
	"testing"
	"testing/synctest"
	"time"
)

// TestPrepareLiveOverlapsCaptureAndJoin 让两项准备各自等对方开始。
// 如果退化为串行，虚拟时钟内的超时会结束测试。
func TestPrepareLiveOverlapsCaptureAndJoin(t *testing.T) {
	synctest.Test(t, func(t *testing.T) {
		joinStarted, videoStarted := make(chan struct{}), make(chan struct{})
		ctx, cancel := context.WithTimeout(context.Background(), time.Second)
		defer cancel()
		// 两个开始信号都发出后才放行，避免用实际耗时来猜测是否并行。
		// 关通道作为一次性通知，即使对端还没运行也能观察到。
		stage := func(started, peer chan struct{}) func(context.Context) error {
			return func(ctx context.Context) error {
				close(started)
				select {
				case <-peer:
					return nil
				case <-ctx.Done():
					return ctx.Err()
				}
			}
		}
		if err := prepareLive(ctx, stage(joinStarted, videoStarted), stage(videoStarted, joinStarted)); err != nil {
			t.Fatal(err)
		}
	})
}

// TestPrepareLiveCancelsPeerOnFailure 复核两种失败方向都能取消对端。
// 返回时必须保留原始失败原因，且对端已经结束，外层才能安全释放资源。
func TestPrepareLiveCancelsPeerOnFailure(t *testing.T) {
	for _, stage := range []string{"room_join", "video_source"} {
		t.Run(stage, func(t *testing.T) {
			synctest.Test(t, func(t *testing.T) {
				// 若取消传递失效，虚拟超时也会唤醒对端，测试能直接报告原始错误已丢失。
				ctx, cancel := context.WithTimeout(context.Background(), time.Second)
				defer cancel()
				failure := errors.New("preparation failed")
				peerExited := make(chan struct{})
				fail := func(context.Context) error { return failure }
				peer := func(ctx context.Context) error {
					<-ctx.Done()
					close(peerExited)
					return ctx.Err()
				}
				join, video := fail, peer
				if stage == "video_source" {
					join, video = peer, fail
				}
				if err := prepareLive(ctx, join, video); !errors.Is(err, failure) {
					t.Fatalf("prepareLive lost the original failure: %v", err)
				}
				// 立即检查对端已经结束，不能等待它在 prepareLive 返回后自行清理。
				select {
				case <-peerExited:
				default:
					t.Fatal("prepareLive returned before the canceled peer exited")
				}
			})
		})
	}
}
