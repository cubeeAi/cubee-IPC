// 配置交接测试使用真实临时媒体、索引及 flock，不启动传感器或修改挂载。
// 验证的目标是文件提交、所有权转移和取消，而不是用人工帧证明硬件录制。
// 交接必须保持唯一写入锁，失败构造不能偷偷接管调用者的存储。
// 没有在断言中伪造“已恢复”标志；完整初始化和分片由现有 Engine 写入。
// 这组主机回归不包含实板拔卡、掉电或驱动阻塞实验。
package recording

import (
	"context"
	"errors"
	"os"
	"path/filepath"
	"testing"
	"time"
)

// TestStoreHandoffKeepsExclusiveOwnership 验证正常收口后锁连续传递给新策略。
// 同一路径的第二个写入器必须在候选尚未启动时仍然被拒绝。
func TestStoreHandoffKeepsExclusiveOwnership(t *testing.T) {
	path := t.TempDir()
	options := testOptions()
	store := openTestStore(t, path, options)
	engine := NewEngine(store, nil)
	if err := engine.Push(engineFrame(time.Now(), 1000000, 1, true)); err != nil {
		t.Fatal(err)
	}
	// 使用 Engine 的真实尾部提交路径，不能只把 file 字段手工清空冒充暂停。
	// Finish 保留目录和排他锁，读取者已经能打开 complete 文件及完整索引。
	if err := engine.Finish("reconfigure"); err != nil {
		t.Fatal(err)
	}
	id := store.index.ID
	if _, err := os.Stat(filepath.Join(path, id+".mp4")); err != nil {
		t.Fatal(err)
	}
	next := options
	next.SegmentSeconds = 10
	next.Audio = true
	candidate, err := NewRunnerWithStore(context.Background(), nil, next, store)
	if err != nil {
		t.Fatal(err)
	}
	// 成功构造后旧调用者不能再关闭 store，停止职责转给候选。
	// 此处没有 StartReady，故不会调用 nil 的媒体管理器或产生音频样本。
	defer candidate.SetAllowed(context.Background(), false)
	contender := newTestDirectory(t, path)
	if _, err = openStore(contender, options); err == nil {
		t.Fatal("handoff released the exclusive writer lock")
	}
	if err = contender.Close(); err != nil {
		t.Fatal(err)
	}
	// 取消尚未开始的候选也要释放 carriedStore，不能永久占住介质。
	// 下一次真实打开必须重新取得锁并从已发布文件恢复历史。
	if err = candidate.SetAllowed(context.Background(), false); err != nil {
		t.Fatal(err)
	}
	reopened := openTestStore(t, path, options)
	defer reopened.Close()
	index, err := readIndex(reopened.dir, id)
	if err != nil || !index.Complete || index.Reason != "reconfigure" {
		t.Fatal("handoff did not publish the old recording", index, err)
	}
	file, err := openIndexedMedia(reopened.dir, index)
	if err != nil {
		t.Fatal(err)
	}
	defer file.Close()
	// 检查实际文件的初始化、摘要和容器，不能只比较内存的 Complete 标志。
	// 录像切换后旧文件继续可读，新文件音轨配置不会改写旧容器。
	if err = verifyCommitted(file, index); err != nil {
		t.Fatal(err)
	}
}

// TestStoreHandoffRejectsChangedIdentity 防止切换协议绕过介质或配额验证。
// 构造失败仍由调用者拥有旧对象，其锁必须保持到明确关闭为止。
func TestStoreHandoffRejectsChangedIdentity(t *testing.T) {
	path := t.TempDir()
	options := testOptions()
	store := openTestStore(t, path, options)
	defer store.Close()
	changed := options
	changed.Storage.RecordingRoot += "-other"
	if _, err := NewRunnerWithStore(context.Background(), nil, changed, store); err == nil {
		t.Fatal("handoff accepted another storage identity")
	}
	changed = options
	changed.MaxSegments++
	if _, err := NewRunnerWithStore(context.Background(), nil, changed, store); err == nil {
		t.Fatal("handoff accepted another catalog budget")
	}
	// 被拒绝的候选不能顺便关闭旧对象，正常写入和结束仍应可用。
	// 使用一个真实 GOP 建立新的媒体和索引，捕获误关闭描述符的错误。
	if err := store.WriteGOP(testInit(t), 1000000, time.Now().UnixMicro(), testSamples(128)); err != nil {
		t.Fatal(err)
	}
	if err := store.Finish("test"); err != nil {
		t.Fatal(err)
	}
}

// TestRecoveryCancellationReleasesWriterLock 验证退出长恢复后不遗留 flock。
// 返回取消不表示数据已被验证；随后正常恢复必须自己重建历史。
func TestRecoveryCancellationReleasesWriterLock(t *testing.T) {
	path := t.TempDir()
	options := testOptions()
	store := openTestStore(t, path, options)
	if err := store.WriteGOP(testInit(t), 1000000, time.Now().UnixMicro(), testSamples(128)); err != nil {
		t.Fatal(err)
	}
	if err := store.Close(); err != nil {
		t.Fatal(err)
	}
	ctx, cancel := context.WithCancel(context.Background())
	cancel()
	options.recoveryContext = ctx
	dir := newTestDirectory(t, path)
	if _, err := openStore(dir, options); !errors.Is(err, context.Canceled) {
		t.Fatal("canceled recovery was accepted", err)
	}
	// openStore 失败时释放内部锁，外层仍负责关闭自己创建的目录句柄。
	// 只有新的完整恢复成功，才可证明退出没有遗留一个无主写入者。
	if err := dir.Close(); err != nil {
		t.Fatal(err)
	}
	options.recoveryContext = nil
	reopened := openTestStore(t, path, options)
	if len(reopened.history) != 1 {
		t.Fatal("cancel changed committed history")
	}
	if err := reopened.Close(); err != nil {
		t.Fatal(err)
	}
}

// TestRollbackWaitsForCandidateCleanup 验证候选迟迟未释放时，旧策略仍保留启动意图。
// 下一次切换超时和隐私关闭均不能绕过候选直接取得 TF 写锁或媒体通道。
func TestRollbackWaitsForCandidateCleanup(t *testing.T) {
	root, cancel := context.WithCancel(context.Background())
	defer cancel()
	old, err := NewRunner(root, nil, testOptions())
	if err != nil {
		t.Fatal(err)
	}
	stopped := make(chan struct{})
	candidate := &Runner{job: &recordJob{done: stopped}}
	if err = old.RestoreAfter(candidate, nil); err != nil {
		t.Fatal(err)
	}
	defer close(stopped)
	if err = old.SetAllowed(root, true); err != nil {
		t.Fatal(err)
	}
	if old.Idle() || !old.Allowed() {
		t.Fatal("retiring candidate lost the ownership gate or previous permission")
	}
	expired, stop := context.WithDeadline(root, time.Now())
	defer stop()
	if store, err := old.Pause(expired); store != nil || !errors.Is(err, context.DeadlineExceeded) || !old.Allowed() {
		t.Fatalf("second switch canceled the pending rollback: store=%v error=%v", store, err)
	}
	shutdown, stopShutdown := context.WithTimeout(root, time.Second)
	defer stopShutdown()
	if err := old.SetAllowed(shutdown, false); err != nil || old.Allowed() {
		t.Fatalf("privacy stop did not cancel pending rollback: %v", err)
	}
}
