package recording

import (
	"log/slog"
	"sync"
)

// StandbyStore 在停录或删除批次之间保管同一挂载的已恢复 Store。
// 待命对象只保留目录、排他锁和历史摘要，采集及媒体文件由原工作者先收口。
type StandbyStore struct {
	// mu 只保护所有权转移。借出的 Store 由借用者独占，文件操作在锁外。
	mu     sync.Mutex
	store  *Store
	closed bool
}

// Park 接管已结束写入的 Store。故障对象或设备已退出时直接关闭。
// 调用后原工作者不得继续读取或关闭该 Store。
func (s *StandbyStore) Park(store *Store) error {
	if store == nil {
		return nil
	}
	if s == nil || store.failed || store.file != nil || store.eventID != "" {
		return store.Close()
	}
	// 在归还写权前同步本轮摘要。文件真实性仍由下次打开时的索引和元数据核对。
	store.checkpointHistory(nil)
	store.detector = nil
	store.onCommit = nil
	store.options.recoveryContext = nil
	s.mu.Lock()
	if s.closed || s.store != nil {
		s.mu.Unlock()
		return store.Close()
	}
	s.store = store
	s.mu.Unlock()
	return nil
}

// take 独占取得待命 Store 并核对存储配置。借用者仍须复查实际挂载。
func (s *StandbyStore) take(options Options) *Store {
	if s == nil {
		return nil
	}
	s.mu.Lock()
	store := s.store
	s.store = nil
	s.mu.Unlock()
	if store != nil && !store.canHandoff(options) {
		closeParkedStore(store)
		return nil
	}
	return store
}

// Release 为介质维护归还当前目录写锁，维护结束后仍允许接纳新挂载。
func (s *StandbyStore) Release() error {
	s.mu.Lock()
	store := s.store
	s.store = nil
	s.mu.Unlock()
	if store != nil {
		return store.Close()
	}
	return nil
}

// Close 释放待命资源。退出期间归还的借出对象直接关闭。
func (s *StandbyStore) Close() error {
	s.mu.Lock()
	s.closed = true
	store := s.store
	s.store = nil
	s.mu.Unlock()
	if store != nil {
		return store.Close()
	}
	return nil
}

// closeParkedStore 释放挂载或配置已失效的待命资源。
func closeParkedStore(store *Store) {
	if err := store.Close(); err != nil {
		slog.Warn("recording standby store close failed", "error", err)
	}
}
