// OSD 媒体集成测试使用现有人工 AU 子进程及真正的 Unix 字节流。
// 不运行海思 SDK，验证的是启动恢复与错误传播，不能代替实板图像验收。
// 新旧本地操作保持各自编号，线协议测试专门断言六号与显式关闭字节。
// 启动钩子只负责准备，不取得额外引用，因此两个消费者始终共用一个进程。
// 结束时等待工作者与子进程收口，测试不以发出取消信号替代资源已释放。
package media

import (
	"context"
	"encoding/binary"
	"errors"
	"io"
	"net"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

// TestPrepareRunsBeforeSharedConsumers 验证恢复先于直播和录像订阅。
// 首次媒体启动只调用一次；第二个角色共用进程，不能重新初始化 Region。
// 错误恢复钩子必须阻止消费者取得引用，而非带着缺失的覆盖层继续工作。
// 子进程路径沿用已有测试包装方式，不传入密钥或外部配置。
func TestPrepareRunsBeforeSharedConsumers(t *testing.T) {
	// 成功与失败使用同一条真实进程路径，隔离钩子的结果这一变量。
	// 人工子进程会正常响应帧协议，不依赖板卡或测试机视频设备。
	for _, rejected := range []bool{false, true} {
		// 显式短前缀防止 Unix socket 地址超长，不能依赖 testing 的长案例名。
		// 文件只在当前临时目录内创建，板级配置只是传给测试包装器的参数。
		root, err := os.MkdirTemp("", "cosd-")
		if err != nil {
			t.Fatal(err)
		}
		// 短目录避免 Unix socket 路径超过一百字节；仅清理本次临时目录。
		// 子进程完全退出之后才移除目录，不能删除仍在监听的测试路径。
		// 重新执行当前测试程序的专用 helper，确保测试使用同一套编解码代码。
		// 正常主测试不会误进入 helper，因为命令行标识必须精确匹配。
		binary, err := os.Executable()
		if err != nil {
			t.Fatal(err)
		}
		// 文件名通过单引号进行 shell 转义，路径中的引号不能变成命令。
		// 包装脚本只转交媒体 socket，不继承任何平台 Token 或设备密钥。
		quote := func(s string) string { return "'" + strings.ReplaceAll(s, "'", "'\"'\"'") + "'" }
		helper := filepath.Join(root, "capture")
		script := "#!/bin/sh\nexec " + quote(binary) + " -test.run='^TestCaptureChildHelper$' -- \"$2\"\n"
		if err = os.WriteFile(helper, []byte(script), 0700); err != nil {
			t.Fatal(err)
		}
		// 五秒覆盖整个准备和引用用例，故障不能让测试永久等待首帧。
		// 真正子进程生命周期由这个根上下文约束，临时操作不会让它逃逸。
		ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		// 钩子在 NewProcess 返回后才可能执行，因此闭包可安全读取本实例。
		// count 只在同步的 Start 调用中更新，读取发生在该调用完成之后。
		var process *Process
		count := 0
		expected := errors.New("OSD restore rejected")
		options := ProcessOptions{Executable: helper, BoardConfig: filepath.Join(root, "board"), SocketPath: filepath.Join(root, "v.sock")}
		// 此钩子代表 OSD 恢复 RPC，只有已通过首个 IDR 检查后才能执行。
		// 订阅列表必须仍为空，直播与录像不能提前拿到未完成准备的实例。
		options.Prepare = func(context.Context) error {
			count++
			// 与生产状态读取使用同一把锁，不通过无锁观察制造竞态假阳性。
			// 不取得 operation/ownership，避免在准备钩子内递归进入启动流程。
			process.mu.Lock()
			defer process.mu.Unlock()
			if len(process.subscribers) != 0 || !process.active {
				t.Error("consumers subscribed before settings restored or SDK not ready")
			}
			// 原始错误身份必须传回 Acquire，不能被吞掉或改成成功状态。
			// 失败分支不需要伪造一份已经生效的显示属性。
			if rejected {
				return expected
			}
			return nil
		}
		// 清理也注册到 testing，任何中途 Fatal 都不能遗留采集子进程。
		// 取消后仍给 Stop 独立时间，确保等待完成而非只发送一个信号。
		t.Cleanup(func() {
			cancel()
			if process != nil {
				stop, done := context.WithTimeout(context.Background(), 5*time.Second)
				defer done()
				_ = process.Stop(stop)
			}
			// 只清理先前 MkdirTemp 返回的精确目录，不拼接系统或用户目标。
			// 这一清理发生在 Stop 等待之后，不删除仍在使用的生产 socket。
			_ = os.RemoveAll(root)
		})
		process, err = NewProcess(ctx, options)
		if err != nil {
			t.Fatal(err)
		}
		// 直播首先取得本地引用，从而触发本轮唯一的真实子进程启动。
		// 返回之前钩子必须完成，不能把后台排队当作显示已恢复。
		viewer, err := process.Acquire(ctx, Viewer)
		if rejected {
			// 清理后既不能有有效引用，也不能仍对外报告采集就绪。
			// count 保证失败不是发生在 helper 或帧格式校验的更早阶段。
			if !errors.Is(err, expected) || viewer != nil || process.Running() || count != 1 {
				t.Fatal("failed OSD preparation leaked usable capture", err)
			}
		} else {
			if err != nil {
				t.Fatal(err)
			}
			// 录像从同一 Process 获取第二个固定角色，不再创建编码器。
			// 第二个角色不得重新初始化静态品牌，现有直播应连续使用原实例。
			recorder, err := process.Acquire(ctx, Recorder)
			if err != nil || count != 1 {
				t.Fatal("second consumer reran settings", err)
			}
			// 释放直播后录像仍持引用，OSD 所在 VENC0 必须继续存在。
			// 只有最后一个角色释放，媒体与两个 Region 才随进程一起退出。
			if err = viewer.Release(ctx); err != nil || !process.Running() {
				t.Fatal("viewer stopped shared recorder", err)
			}
			if err = recorder.Release(ctx); err != nil {
				t.Fatal(err)
			}
		}
		cancel()
		if err = os.RemoveAll(root); err != nil {
			t.Fatal(err)
		}
	}
}

// TestOSDControlWire 核对操作六经过真正 CCP1 编解码和有限长响应校验。
// 关闭载荷只有零模式字节，不能被省略为旧时间命令的空载荷。
// SDK 错误码保留为执行器错误，非空成功响应必须拒绝，不能缓存垃圾。
// 所有连接和工作者在每个子用例结束时完成清理，不访问生产端点。
// 服务端按真实小端头部回应，不直接调用 DeviceControl 内部解析函数。
// 三个案例分别覆盖成功、SDK 不支持以及损坏的成功载荷长度。
// 地址属于测试创建的私有目录，不会连接已安装应用的 .control 端点。
func TestOSDControlWire(t *testing.T) {
	for _, tc := range []struct {
		name      string
		code      int32
		size      uint32
		wantError bool
	}{
		{name: "off"}, {name: "sdk-failure", code: -95, wantError: true},
		{name: "unexpected-body", size: 1, wantError: true},
	} {
		// 独立连接使前一例的错误码与响应残留不可能污染后一例。
		// 负例依然收到完整响应头，失败应来自语义校验而非随机 EOF。
		t.Run(tc.name, func(t *testing.T) {
			directory, err := os.MkdirTemp("", "cow-")
			if err != nil {
				t.Fatal(err)
			}
			t.Cleanup(func() { _ = os.RemoveAll(directory) })
			path := filepath.Join(directory, "m.sock")
			// 使用真正 Unix stream 覆盖生产 Dial、ReadFull 及固定魔数处理。
			// 监听失败应立刻终止，不退回内存回调来掩盖地址或协议问题。
			listener, err := net.Listen("unix", path+".control")
			if err != nil {
				t.Fatal(err)
			}
			defer listener.Close()
			// 单槽结果通道保证客户端提前失败时服务端仍可报告并结束。
			// 每个案例只有一个后台工作者，末尾通过该通道同步资源释放。
			done := make(chan error, 1)
			go func() {
				conn, err := listener.Accept()
				if err != nil {
					done <- err
					return
				}
				defer conn.Close()
				// 所有读取和发送共享连接截止时间，不允许半包让服务端永久挂起。
				// 客户端关闭时 defer 归还本次描述符，不影响其他测试连接。
				if err = conn.SetDeadline(time.Now().Add(2 * time.Second)); err != nil {
					done <- err
					return
				}
				// 十二字节头加一字节关闭模式，零值不能因省略而变成空请求体。
				// 固定数组禁止根据外部长度无界分配测试缓冲。
				var request [13]byte
				_, err = io.ReadFull(conn, request[:])
				if err == nil && (string(request[:4]) != "CCP1" || request[4] != DeviceOSD || binary.LittleEndian.Uint32(request[8:12]) != 1 || request[12] != 0) {
					err = errors.New("wrong OSD operation or off payload")
				}
				if err == nil {
					// 错误码按有符号位模式写入，不把 -95 转成一个成功的正数。
					// 超出预期的成功体长只有头部即可判错，无需读取额外垃圾。
					var response [8]byte
					binary.LittleEndian.PutUint32(response[:4], uint32(tc.code))
					binary.LittleEndian.PutUint32(response[4:], tc.size)
					_, err = conn.Write(response[:])
				}
				done <- err
			}()
			// active 仅用于这个无子进程协议 fixture，不代表任何真实硬件证据。
			// 生产 DeviceControl 的完整请求/响应校验仍原样执行。
			process := &Process{active: true, options: ProcessOptions{SocketPath: path}}
			_, err = process.DeviceControl(context.Background(), DeviceOSD, []byte{0})
			if (err != nil) != tc.wantError {
				t.Fatal("wrong OSD control result", err)
			}
			// 属性层依赖原始 SDK 错误识别 UNSUPPORTED，因此还核对具体数值。
			// 普通连接错误不足以替代这条检查。
			if tc.code != 0 {
				var sdk *AudioError
				if !errors.As(err, &sdk) || sdk.Code != tc.code {
					t.Fatal("SDK unsupported code lost", err)
				}
			}
			// 客户端结束后等待服务端报告，避免测试成功但后台仍借用路径。
			// 发送或魔数检查失败都必须让整项回归失败。
			if err = <-done; err != nil {
				t.Fatal(err)
			}
		})
	}
}
