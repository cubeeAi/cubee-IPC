// 网络通知属于一次 MQTT 会话，与录像、摄像头许可和 DHCP 客户端的寿命无关。
// 两个后台读取者只写同一个失效标志，只有控制循环会读快照或发布 MQTT。
// 通知不携带地址内容，因此重连不能从队列里重放已经过期的接口状态。
package device

import (
	"errors"
	"log/slog"
	"os"
	"path/filepath"
	"sync"

	"github.com/fsnotify/fsnotify"
	"golang.org/x/sys/unix"
)

// watch 建立当前 MQTT 会话的只读事件订阅；调用者先订阅再取快照以覆盖初始化窗口。
// 返回的单槽只表示需要重读，消费者再慢也不会积压 DHCP 的旧地址和路由。
// 两类通知独立，单个监听器不可用时仍可由另一个监听器及普通全量校准。
func (n *wiredNetwork) watch() (<-chan struct{}, func()) {
	if n == nil {
		return nil, func() {} // 无有线出口时 nil 通道会禁用 session 的 select 分支。
	}
	changes := make(chan struct{}, 1) // 只存一个失效信号，不存可过期的采样值。
	notify := func() {
		// 生产者不等待 MQTT 发布，已有通知覆盖期间其余变化。
		select {
		case changes <- struct{}{}:
		default: // 控制循环尚未消费上一次唤醒。
		}
	}
	// 新会话启动前先确认上一组文件读取者全部退出，避免叠加设备描述符用量。
	var workers sync.WaitGroup
	route, err := routeNotifications()
	if err != nil { // 只影响即时网口变化，不影响 DHCP 或 MQTT 连接。
		slog.Warn("wired interface notifications unavailable", "error", err)
	} else {
		workers.Go(func() {
			// 只订阅链路、IPv4 地址和 IPv4 路由组。消息本身不作为状态来源；
			// 内核溢出或单个报文截断时同样重新采样，不解析残缺的增删记录。
			// 只需要知道此次 read 收到通知，一块固定缓冲足以唤醒读取者。
			var buf [4096]byte
			for {
				_, err := route.Read(buf[:])                     // 空闲时在内核等待，无定时器。
				if err != nil && !errors.Is(err, unix.ENOBUFS) { // ENOBUFS 只表示曾丢通知，socket 仍可用。
					// 正常重连会主动关闭 socket；只有非预期中止值得记录。
					if !errors.Is(err, os.ErrClosed) {
						slog.Warn("wired interface notifications stopped", "error", err)
					}
					return
				}
				notify()
			}
		})
	}

	// DHCP 通过 rename 替换解析器文件；目录监听在该路径换 inode 后仍能工作。
	// 限定文件名和事件类型，避免同目录的无关写入触发网络采样。
	dns, err := fsnotify.NewWatcher()
	if err == nil {
		err = dns.Add(filepath.Dir(n.resolver)) // 文件当前不存在时也能观察随后创建。
	}
	if err != nil {
		if dns != nil {
			dns.Close()
			dns = nil // Add 失败的实例已关闭，不再移交给会话回收。
		}
		slog.Warn("DNS configuration notifications unavailable", "error", err)
	} else {
		// 文件可能是指向运行目录的符号链接。先监听目标再采样，避免漏掉仅 DNS 变化。
		target := watchResolverTarget(dns, n.resolver, n.resolver)
		workers.Go(func() {
			for {
				select {
				case event, ok := <-dns.Events:
					if !ok {
						return
					}
					// 过滤同目录的临时文件。仅当配置路径被替换时才可能切换到另一个目录。
					if event.Name != n.resolver && event.Name != target { // 两者可能在同一被监控目录内。
						continue
					}
					if event.Op&(fsnotify.Create|fsnotify.Write|fsnotify.Remove|fsnotify.Rename|fsnotify.Chmod) != 0 {
						if event.Name == n.resolver { // DHCP 可能用普通文件替换旧符号链接。
							target = watchResolverTarget(dns, n.resolver, target)
						}
						notify()
					}
				case _, ok := <-dns.Errors: // 错误流和文件事件流随 Watcher 一起关闭。
					if !ok {
						return
					}
					// 溢出时既可能丢失 DNS 内容变化，也可能丢失符号链接替换。
					target = watchResolverTarget(dns, n.resolver, target)
					notify()
				}
			}
		})
	}
	// 会话的所有返回路径都调用此函数。关闭句柄可唤醒阻塞读，不用定时检查退出。
	// 待两个读取者释放引用才允许下一连接建立监听；changes 始终由消费者放弃。
	return changes, func() {
		if route != nil {
			route.Close()
		}
		if dns != nil {
			dns.Close() // 释放 inotify 描述符并关闭事件通道。
		}
		workers.Wait() // 返回时后台不再引用本次会话与目标目录。
	}
}

// watchResolverTarget 同时观察配置路径与实际解析器文件的目录。
// DHCP 替换链接后只保留新目录；同目录的两个名字共用一个 inotify 监听。
// 目标文件暂时缺失时保留直接链接指向的路径，随后创建文件也能触发重读。
func watchResolverTarget(w *fsnotify.Watcher, path, previous string) string {
	target := path
	if link, err := os.Readlink(path); err == nil { // 普通文件通过配置路径本身就能观测。
		if !filepath.IsAbs(link) {
			link = filepath.Join(filepath.Dir(path), link) // 相对链接的基准是配置所在目录。
		}
		target = filepath.Clean(link)
		if resolved, err := filepath.EvalSymlinks(target); err == nil { // 已存在的多层链接定位到实际文件。
			target = resolved
		}
	}
	// 记录目录所有权，目标和配置共用目录时不能误删基础 watch。
	base, oldDir, newDir := filepath.Dir(path), filepath.Dir(previous), filepath.Dir(target)
	if oldDir != newDir { // 同目录换文件只更新过滤名，不重新登记目录。
		if oldDir != base {
			// 旧目标目录已删除时内核可能已自动解除 watch，此处不影响新目录登记。
			_ = w.Remove(oldDir)
		}
		if newDir != base {
			// 配置文件所在目录始终保留。目标不可监听时普通全量仍读取当前值。
			if err := w.Add(newDir); err != nil {
				slog.Warn("DNS target directory notifications unavailable", "error", err)
				return path
			}
		}
	}
	return target
}

// routeNotifications 只订阅内核多播，不发设置接口、地址或路由的命令。
// 非阻塞 FD 交给 Go 的文件轮询器，因此关闭 os.File 可打断等待中的 Read。
// 订阅失败在移交所有权之前释放原始 FD。
func routeNotifications() (*os.File, error) {
	fd, err := unix.Socket(unix.AF_NETLINK, unix.SOCK_RAW|unix.SOCK_NONBLOCK|unix.SOCK_CLOEXEC, unix.NETLINK_ROUTE)
	if err != nil {
		return nil, err
	}
	// Groups 不含相邻节点和数据包事件，常规网络流量不会驱动采样。
	addr := &unix.SockaddrNetlink{Family: unix.AF_NETLINK, Groups: unix.RTMGRP_LINK | unix.RTMGRP_IPV4_IFADDR | unix.RTMGRP_IPV4_ROUTE}
	// 不指定 netlink 端口 ID，让内核分配，避免和本进程其他 netlink socket 冲突。
	if err = unix.Bind(fd, addr); err != nil {
		unix.Close(fd) // 还未移交给 os.File，绑定失败须由创建者收口。
		return nil, err
	}
	return os.NewFile(uintptr(fd), "wired-route-notifications"), nil // 所有权随返回值转交会话。
}
