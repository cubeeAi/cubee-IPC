// 恢复回归使用真实临时文件，并复现生产 Directory.Open 的上下文错误包装。
// 主机替身原来直接返回 os.PathError，无法发现 os.IsNotExist 的识别差异。
// 测试只修正错误分类，仍要求核对已提交内容；不自动丢弃损坏录像。
package recording

import (
	"bytes"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

// wrappedOpenDirectory 保留测试目录的真实事务，只包装打开失败。
// denyFinal 用于区分真实权限错误与最终文件不存在，不能把前者当成恢复许可。
// 其他方法委托原目录，文件同步、截尾和改名仍是实际操作。
type wrappedOpenDirectory struct {
	directory
	denyFinal bool
}

// Open 与生产存储层相同，用 fmt.Errorf 包住原始文件系统错误。
// 成功结果不改变所有权；错误结果不返回可关闭的文件句柄。
func (d *wrappedOpenDirectory) Open(name string, create bool) (*os.File, error) {
	if d.denyFinal && strings.HasSuffix(name, ".mp4") {
		return nil, fmt.Errorf("open recording file: %w", os.ErrPermission)
	}
	file, err := d.directory.Open(name, create)
	if err != nil {
		return nil, fmt.Errorf("open recording file: %w", err)
	}
	return file, nil
}

// TestRecoveryHandlesWrappedOpenErrors 覆盖有效恢复、已提交损坏和权限失败。
// 已发布的索引配 .partial 是崩溃后正常状态，不是媒体文件已经丢失。
// 只有有效内容可截到持久边界并发布最终名；错误不能删除或截短原文件。
// 该测试不挂载 TF、不模拟硬件数据，也不修改任何产品目录。
// 完整媒体已损坏时保持失败是必要保护，不能把“不报错”作为唯一成功标准。
// 本回归不制造物理断电，不从主机临时文件测试推导 TF 掉电保证。
// 三个结果分别限制兼容备用名称、内容完整性和权限边界，互不替代。
// 源字段只来自当前用例生成的受管索引，不接收网络提供的路径或偏移。
func TestRecoveryHandlesWrappedOpenErrors(t *testing.T) {
	for _, name := range []string{"committed-partial", "corrupt-committed", "permission"} {
		t.Run(name, func(t *testing.T) {
			// 首个 GOP 显式提交，第二个只写尾部，使恢复边界可独立核对。
			// 相比手写一个索引，生产 Store 建立的摘要和容器可以发现错误恢复。
			// 每个案例独占目录和锁，错误保留断言不会被另一案例的清理掩盖。
			// 参数来自既有合法测试配置，只改变与提交节拍相关的两个值。
			path := t.TempDir()
			options := testOptions()
			options.SegmentSeconds = 60
			options.SyncInterval = 30 * time.Second
			store := openTestStore(t, path, options)
			begin := time.Now().UnixMicro()
			init := testInit(t)
			if err := store.WriteGOP(init, 1000000, begin, testSamples(128)); err != nil {
				t.Fatal(err)
			}
			if err := store.checkpoint(); err != nil {
				t.Fatal(err)
			}
			// ID 和 Bytes 在第二次追加前保存，避免用已变化的内存索引当恢复目标。
			// 这两个事实也用于之后核对文件名没有被替换成另一代次。
			committed, id := store.index.Bytes, store.index.ID
			// 追加尚未索引的数据，恢复后不得把这段尾部冒充持久覆盖。
			// 保存提交边界来自第一次快照，不依赖恢复代码自己的返回值。
			if err := store.WriteGOP(init, 2000000, begin+1000000, testSamples(128)); err != nil {
				t.Fatal(err)
			}
			// 损坏和权限分支都仍保留实际 partial，不能靠文件根本不存在使测试通过。
			// 校验失败的期望是原件不变，成功恢复的期望才是截去未提交尾部。
			if name == "corrupt-committed" {
				// XOR 确保已提交片段内确有字节变化，不能偶然写回相同数据。
				// 损坏索引之外的尾部不应阻止正常恢复，本例故意破坏承诺范围。
				offset := int64(store.index.Fragments[0].Offset) + 20
				var value [1]byte
				if _, err := store.file.ReadAt(value[:], offset); err != nil {
					t.Fatal(err)
				}
				value[0] ^= 255
				if _, err := store.file.WriteAt(value[:], offset); err != nil {
					t.Fatal(err)
				}
			}
			// 关闭原始句柄模拟进程退出，绕过正常 Finish，不删除任何媒体。
			// 新恢复对象必须从正式索引和文件重建状态，不能借用原内存快照。
			// 先关闭媒体再关闭锁和目录，模拟进程死亡时的描述符释放边界。
			// 不调用 Store.Close，防止它顺便提交第二 GOP 并掩盖崩溃场景。
			if err := store.file.Close(); err != nil {
				t.Fatal(err)
			}
			if err := store.lock.Close(); err != nil {
				t.Fatal(err)
			}
			if err := store.dir.Close(); err != nil {
				t.Fatal(err)
			}
			// 保存完整原字节用于失败路径比较，不能仅用 stat 长度证明没有破坏。
			// 本次人工数据很小且有固定预算，不会把真实录像加载到测试内存。
			before, err := os.ReadFile(filepath.Join(path, id+".partial"))
			if err != nil {
				t.Fatal(err)
			}
			// 独立新目录对象保证后续结果来自磁盘，不借用已经关闭的 Store。
			// 包装器只改变错误链形态，成功读写仍由原测试目录完成。
			wrapped := &wrappedOpenDirectory{directory: newTestDirectory(t, path), denyFinal: name == "permission"}
			// 生产 openStore 路径承担锁、索引与完整性检查，不直接调内部改名辅助函数。
			// 返回错误时目录仍归测试持有，需要独立 Close 防止用例自身泄漏。
			recovered, err := openStore(wrapped, options)
			if name != "committed-partial" {
				// 错误不能静默变成恢复成功，所有原字节和索引都必须保留。
				// 权限错误继续保留其身份，不因已知有 partial 就绕过访问失败。
				if err == nil {
					recovered.Close()
					t.Fatal("invalid recovery accepted")
				}
				if closeErr := wrapped.Close(); closeErr != nil {
					t.Fatal(closeErr)
				}
				if name == "permission" && !errors.Is(err, os.ErrPermission) {
					t.Fatal("permission error misclassified", err)
				}
				// 权限错误不能被当作 ENOENT，损坏也不能通过删除索引假装恢复。
				// 同时检查媒体和索引，排除只保留其中一项的错误清理。
				after, readErr := os.ReadFile(filepath.Join(path, id+".partial"))
				if readErr != nil || !bytes.Equal(before, after) {
					t.Fatal("failed recovery changed media", readErr)
				}
				if _, statErr := os.Stat(filepath.Join(path, id+".idx")); statErr != nil {
					t.Fatal("failed recovery removed index", statErr)
				}
				return
			}
			// 成功后检查最终文件及索引事实，不能只凭 openStore 返回 nil 判断。
			// .partial 退出活动命名空间，历史范围仍保持原已提交内容。
			if err != nil {
				wrapped.Close()
				t.Fatal("wrapped ENOENT blocked partial recovery", err)
			}
			// 正常关闭释放恢复对象的目录及 flock，之后使用新目录再次检查。
			// Close 成功也不能替代文件长度与提交事实的独立断言。
			if err = recovered.Close(); err != nil {
				t.Fatal(err)
			}
			stat, err := os.Stat(filepath.Join(path, id+".mp4"))
			if err != nil || uint64(stat.Size()) != committed {
				t.Fatal("wrong recovered boundary", err)
			}
			// 最终索引必须说明 recovered，不能只创建一个同名空 mp4 满足存在性检查。
			// 唯一已提交 GOP 数仍为一，未同步第二 GOP 不得进入回看范围。
			dir := newTestDirectory(t, path)
			defer dir.Close()
			index, err := readIndex(dir, id)
			if err != nil || !index.Complete || index.Reason != "recovered" || len(index.Fragments) != 1 {
				t.Fatal("recovery facts wrong", err)
			}
			// 最终验证初始化、片段摘要与容器，防止只改名称或长度假装恢复。
			// 旧文件的 UTC 和业务身份由原索引继承，不分配一条伪造的新录像。
			// 重新打开最终名称，证明恢复已走完 partial 到 mp4 的发布事务。
			// 真实句柄由当前测试负责归还，不能让测试持有者阻碍后续目录清理。
			file, err := dir.Open(id+".mp4", false)
			if err != nil {
				t.Fatal(err)
			}
			defer file.Close()
			// 校验直接读取最终字节，因此修改索引自报字段不能伪装成修复成功。
			// 这是封装与摘要回归，像素正确性仍属于独立真实媒体验收。
			if err = verifyCommitted(file, index); err != nil {
				t.Fatal(err)
			}
		})
	}
}
