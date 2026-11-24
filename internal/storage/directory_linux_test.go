// 描述符保护测试不要求主机挂载或格式化任何介质。
// 人工失效的挂载代际必须阻止全部写入口，不能退回临时目录继续写。
package storage

import (
	"os"
	"path/filepath"
	"testing"
)

// TestDirectoryRejectsInvalidatedMount 验证旧挂载代际在文件操作前失效。
// 这里直接构造失效对象以隔离检查，不绕过公开 OpenDirectory 的块设备预检。
// 真实拔卡和内核 I/O 行为仍须由独立实板验收确认。
func TestDirectoryRejectsInvalidatedMount(t *testing.T) {
	path := t.TempDir()
	root, err := os.Open(path)
	if err != nil {
		t.Fatal(err)
	}
	defer root.Close()
	// 不存在的 mount ID 模拟卡已被卸下或替换；路径本身仍然可写。
	dir := &Directory{root: root, mountID: "18446744073709551615", options: Options{MountPoint: "/mnt/test-card", RecordingRoot: path}}
	// 各入口必须先验证身份，连排他锁文件也不能落到错误介质。
	if file, err := dir.Open("new.partial", true); err == nil {
		file.Close()
		t.Fatal("write accepted invalid mount")
	}
	if file, err := dir.Lock(); err == nil {
		file.Close()
		t.Fatal("lock accepted invalid mount")
	}
	if err := dir.Rename("old.partial", "new.mp4", false); err == nil {
		t.Fatal("rename accepted invalid mount")
	}
	if err := dir.Remove("old.mp4"); err == nil {
		t.Fatal("remove accepted invalid mount")
	}
	// 扫描也不能在未知目录中返回成功，避免把 NAND 文件误计为卡上录像。
	if err := dir.Names(func(string) error { t.Fatal("visited invalid mount"); return nil }); err == nil {
		t.Fatal("scan accepted invalid mount")
	}
	// 所有失败入口执行完仍应保持空目录，检查不能只依赖返回了某个错误。
	// 尤其锁文件的 O_CREAT 必须在挂载代际检查之后发生。
	// 本用例不需要 root 挂载权限，也不对主机真实设备做任何操作。
	entries, err := os.ReadDir(path)
	if err != nil || len(entries) != 0 {
		t.Fatal("invalid mount operation created files", entries, err)
	}
}

// TestLeafAndAncestorSymlinks 检查上层目录与单文件名的不同输入边界。
// safeLeaf 不负责路径清洗，openDirectory 不跟随任意一级软链接。
// 这些检查避免恶意名称或管理员路径错误跨出既定录像目录。
func TestLeafAndAncestorSymlinks(t *testing.T) {
	// 文件名只允许单个简单组件；控制字符不能污染日志或协议输出。
	for _, name := range []string{"", ".", "..", "../x", "a/b", "/root", "x\n", "x\\y"} {
		if safeLeaf(name) {
			t.Fatal("unsafe file name accepted", name)
		}
	}
	// 普通受管文件名与内部锁文件都是合法组件，不应误拒绝点号后缀。
	// 允许内部管理文件名只是语法检查通过，实际删除仍需上层合法索引授权。
	// 路径检查与历史清理判断分别负责不同边界，不能把安全名称当作可删证据。
	// 该测试不根据当前用户权限改变规则，root 同样不能绕过 NOFOLLOW。
	// 拒绝符号链接后由 testing 清理临时目录，不调用递归删除生产路径。
	for _, name := range []string{"rec-001.partial", ".cubee-recorder.lock"} {
		if !safeLeaf(name) {
			t.Fatal("safe file name rejected", name)
		}
	}
	// 使用局部自引用软链接，路径访问即使能解析也必须被 NOFOLLOW 拒绝。
	// 测试目录存在且可写，失败原因不能是目标不存在或权限不足。
	// 公开录像目录会逐级执行此保护，祖先与末级同样受约束。
	path := t.TempDir()
	if err := os.Symlink(path, filepath.Join(path, "alias")); err != nil {
		t.Fatal(err)
	}
	// 即使软链接指回相同目录，也不能以它绕过固定目录的逐级检查。
	// 若错误实现打开成功，先关闭意外得到的描述符再使测试失败。
	// 避免测试自身资源泄漏掩盖后续用例的句柄或锁行为。
	if fd, err := openDirectory(filepath.Join(path, "alias")); err == nil {
		os.NewFile(uintptr(fd), "unexpected").Close()
		t.Fatal("directory followed symlink")
	}
}

// TestLocationIdentityIgnoresFATInode 验证只读目录缓存区分真实换卡和路径变化。
func TestLocationIdentityIgnoresFATInode(t *testing.T) {
	location := Options{RecordingRoot: "/mnt/test-card/cubee/recordings"}
	before := Directory{mountID: "21", device: 45825, identity: "21:45825:235055538", options: location}
	after := Directory{mountID: "21", device: 45825, identity: "21:45825:235097495", options: location}
	if before.Identity() == after.Identity() || before.LocationIdentity() != after.LocationIdentity() {
		t.Fatal("FAT inode reassignment invalidated fixed directory location")
	}
	after.mountID = "22"
	if before.LocationIdentity() == after.LocationIdentity() {
		t.Fatal("remount reused previous archive location")
	}
	after.mountID = before.mountID
	after.options.RecordingRoot = "/mnt/test-card/current"
	if before.LocationIdentity() == after.LocationIdentity() {
		t.Fatal("unrelated directory reused archive location")
	}
}
