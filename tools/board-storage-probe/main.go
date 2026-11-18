// 存储预检只读取内核、介质签名和目录容量，不启动媒体或连接网络。
// 所有目标通过参数明确给出；输出不包含用户文件内容。
package main

import (
	"encoding/json"
	"flag"
	"fmt"
	"os"

	"github.com/cubeeAi/cubee-IPC/internal/storage"
)

// main 为存储预检提供可独立放入 /run 的小型诊断入口。
// 返回码 0 表示只读预检通过；1 表示目标不可用或读取失败；2 表示参数错误。
// 写入性能、耐久性和录像播放需要后续独立验收。
// 程序没有格式化、挂载、修复或目录创建选项。
// 所有默认值仅定位本项目的 TF 路径，不对介质执行写操作。
func main() {
	// 默认分区与仓库示例一致，操作者可显式覆盖目标。
	// 标志解析只创建参数，不会访问设备节点。
	device := flag.String("device", "/dev/mmcblk0p1", "expected recording block partition")
	mount := flag.String("mount", "/mnt/mmcblk0p1", "expected dedicated recording mount point")
	root := flag.String("root", "/mnt/mmcblk0p1/cubee/recordings", "recording directory strictly beneath mount point")
	flag.Parse()
	options := storage.Options{Device: *device, MountPoint: *mount, RecordingRoot: *root}
	// 位置参数及非法路径在访问设备前拒绝。
	// 不从任意已有目录推断卡已经挂载。
	if err := options.Validate(); err != nil || flag.NArg() != 0 {
		fmt.Fprintln(os.Stderr, "storage probe requires clean absolute device/mount/root paths and no positional arguments")
		os.Exit(2)
	}
	// 设备错误仍返回可检查的失败快照，便于保存真实现场结果。
	report, err := storage.Probe(options)
	// 失败也保留结构化快照，便于区分未挂载和真实介质错误。
	// 详细系统错误只写 stderr，不把失败伪造为 Ready。
	if writeErr := json.NewEncoder(os.Stdout).Encode(report); writeErr != nil {
		os.Exit(1)
	}
	if err != nil {
		fmt.Fprintln(os.Stderr, "storage preflight:", err)
		os.Exit(1)
	}
	// 未就绪不能使用退出码零，以免自动验收误判为录像已可用。
	if !report.Ready {
		os.Exit(1)
	}
}
