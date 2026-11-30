// 自动准备先核对完整的登记卡身份。设备的开机观察者和录像工作者共用启动检查。
// 普通 Prepare 只挂载；启动入口可对未挂载的登记 FAT32 卷执行保守检查和修复。
// 只读查询和 Probe 不调用这里，查看录像不会产生挂载或目录创建副作用。
// 准备事务只发生在取得存储写入对象之前，不与当前录像文件交错。
// 卡缺失或身份不符时返回诊断，由原有录像退避和存储观察者重新核对。
// 现有挂载只能安全复用或明确拒绝，不自动 remount 为可写。
// 新挂载使用固定分区和空挂载点描述符，禁止解析成其他绝对路径。
// 挂载成功后重新打开可见卷根，设备和权限核对通过才创建录像子目录。
// 所有权和挂载代际逐级确认，避免路径替换使文件写入回退到 NAND。
// 挂载点本身位于 NAND，但仅允许空目录，不在未挂载时创建 cubee/recordings。
// 正常写入与只读查询继续走 Directory，复用每批操作的真实挂载检查。
// 检查未挂载卷时发现影响已有文件的故障，只保留现场并返回原因。
// 系统调用失败需保留并上报，不能清空现有数据来让下一次尝试通过。
// context 限制步骤之间的继续执行，不能中断内核卡 I/O；控制面仍可取消采集意图。
// 发布录像与时间索引属于 Store，Prepare 成功不冒充实际录像已经提交。
package storage

import (
	"context"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strconv"
	"strings"

	"golang.org/x/sys/unix"
)

// Prepare 核对已登记专用卡，必要时挂载 FAT32，再准备私有录像子目录。
// 返回 mounted 仅表示本次确实新建挂载，不代表已经有录像帧持久提交。
// 调用者在后台工作者中执行；卡 I/O 阻塞不能被 context 强杀。
// 上层必须串行化同卡挂载与修复，超时后需等当前磁盘操作返回。
func Prepare(ctx context.Context, options Options, identity MountIdentity) (bool, error) {
	return prepare(ctx, options, identity, nil)
}

// prepare 在挂载前为启动工作者保留一个已验证身份的检查点。格式化结果验证
// 使用普通 Prepare，避免改变格式化确认的事务语义。
func prepare(ctx context.Context, options Options, identity MountIdentity,
	check func(context.Context, Options, MountIdentity, *os.File, uint64) error) (mounted bool, result error) {
	// 纯参数校验和取消检查先于设备打开，不允许损坏配置触发挂载动作。
	// 有效身份只授予本次指定分区的准备权限，不扩大为通用磁盘管理接口。
	// root 检查限制生产副作用入口，单元测试只直接验证纯校验与局部目录辅助函数。
	if err := identity.Validate(options); err != nil {
		return false, err
	}
	if err := ctx.Err(); err != nil {
		return false, err
	}
	if os.Geteuid() != 0 {
		return false, errors.New("automatic recording mount requires root")
	}
	// 打开整个事务使用的同一个分区描述符，不跟随设备节点末级软链接。
	// 文件不是块设备时立即退出，不能把测试镜像文件作为生产卡后端。
	fd, err := unix.Open(options.Device, unix.O_RDONLY|unix.O_CLOEXEC|unix.O_NOFOLLOW|unix.O_NONBLOCK, 0)
	if err != nil {
		return false, fmt.Errorf("open automatic recording partition: %w", err)
	}
	// partition 接管唯一原始 FD，之后只由这个 os.File 关闭，避免双重释放。
	// 命名返回值合并最终关闭错误，成功条件不能忽略事务尾声的句柄失败。
	partition := os.NewFile(uintptr(fd), options.Device)
	defer func() { result = errors.Join(result, partition.Close()) }()
	var stat unix.Stat_t
	if err = unix.Fstat(fd, &stat); err != nil {
		return false, err
	}
	if stat.Mode&unix.S_IFMT != unix.S_IFBLK {
		return false, errors.New("automatic recording target is not a block device")
	}
	// 对真实对象的类型检查先于 ReadAt，不能对普通镜像文件宣称硬件身份成功。
	// 内核设备号随本次打开固定，路径节点后来变化也不改变此值。
	device := uint64(stat.Rdev)
	if err = verifyCardIdentity(partition, options, identity, device); err != nil {
		return false, err
	}
	// 身份匹配之前没有任何目录写入。现有错误挂载只能报错，不自动覆盖或改成可写。
	// 另处已经挂载此分区也拒绝，避免同一 FAT 卷形成两套独立写入视图。
	mounts, err := recordingMounts()
	if err != nil {
		return false, err
	}
	existing, err := preparedMount(mounts, options, device)
	if err != nil {
		return false, err
	}
	// 只在清单明确表示没有目标挂载时进入创建路径。
	// 错误卷、只读卷和堆叠挂载已经返回错误，不会被新挂载掩盖。
	// 先固定空目录，之后即使管理员重命名路径，也不改写另一个新目录。
	if !existing {
		target, err := emptyMountPoint(options.MountPoint)
		if err != nil {
			return false, err
		}
		// target 固定的是挂载前空目录；新挂载建立后仍需从可见路径重新打开卷根。
		// 旧目录 FD 不被当作新 FAT 根使用，防止错误地在原 NAND 目录创建录像树。
		defer func() { result = errors.Join(result, target.Close()) }()
		// 在真正挂载前再读一次内核清单及卡身份，处理枚举或管理员操作的交错。
		// 目标用已固定的目录 FD，路径替换不会让 mount 转向另一个 NAND 目录。
		if err = ctx.Err(); err != nil {
			return false, err
		}
		mounts, err = recordingMounts()
		if err != nil {
			return false, err
		}
		// 检查期间其他管理者可能完成挂载；此时要求重试并重新核对，避免叠加挂载。
		// 重复尝试来自同一个录像工作者，不产生并行挂载或第二个媒体所有者。
		if existing, err = preparedMount(mounts, options, device); err != nil || existing {
			if err == nil {
				err = errors.New("recording mount changed during preparation; retry required")
			}
			return false, err
		}
		if err = verifyCardIdentity(partition, options, identity, device); err != nil {
			return false, err
		}
		if check != nil {
			if err = check(ctx, options, identity, partition, device); err != nil {
				return false, err
			}
			if err = ctx.Err(); err != nil {
				return false, err
			}
			if err = verifyCardIdentity(partition, options, identity, device); err != nil {
				return false, err
			}
			mounts, err = recordingMounts()
			if err != nil {
				return false, err
			}
			if existing, err = preparedMount(mounts, options, device); err != nil || existing {
				if err == nil {
					err = errors.New("recording mount changed during FAT check; retry required")
				}
				return false, err
			}
		}
		// proc FD 路径引用已经打开的内核对象，采用标准 mount 系统调用。
		// 不运行 shell、mount 命令或隐式模块加载工具，不把配置字符串当作脚本执行。
		// 挂载参数固定为无执行/设备/提权权限及私有 FAT 掩码，不接受任意选项注入。
		sourcePath := fmt.Sprintf("/proc/self/fd/%d", partition.Fd())
		targetPath := fmt.Sprintf("/proc/self/fd/%d", target.Fd())
		// 这些标志不依赖卡上可修改的配置文件，启动重试也不会逐步放宽限制。
		// 已登记身份失配时前面已经退出，不会借重试转向其他插槽或磁盘。
		// 系统调用成功只建立挂载，目录私有性与真实就绪仍由后置检查保证。
		flags := uintptr(unix.MS_NOSUID | unix.MS_NODEV | unix.MS_NOEXEC | unix.MS_NOATIME)
		if err = unix.Mount(sourcePath, targetPath, "vfat", flags, "fmask=0177,dmask=0077,errors=remount-ro"); err != nil {
			return false, fmt.Errorf("mount prepared recording FAT32 partition: %w", err)
		}
		// 这里只记录本次是否创建了挂载，后续身份、目录和容量仍可能失败。
		// 失败时不自动卸载：外部并发管理行为未知，不能猜测哪个卷仍可安全移除。
		mounted = true
	}
	// 重新解析可见挂载并核对身份之后，才允许创建录像目录。
	// 后置检查失败保留错误，不猜测哪一次管理员挂载可安全卸载。
	mounts, err = recordingMounts()
	if err != nil {
		return mounted, err
	}
	if existing, err = preparedMount(mounts, options, device); err != nil || !existing {
		if err == nil {
			err = errors.New("prepared recording mount is not visible")
		}
		return mounted, err
	}
	if err = ctx.Err(); err != nil {
		return mounted, err
	}
	// 卡在 mount 期间被移除或更换时，后置身份检查必须阻止进一步写入。
	// 错误保留真实挂载状态供管理员处理，程序不自动猜测可卸载哪个卷。
	if err = verifyCardIdentity(partition, options, identity, device); err != nil {
		return mounted, err
	}
	// 取消在目录写入前再次核对，全局摄像头许可关闭后不继续准备新工作。
	// 目录树函数还会逐级检查上下文和固定 FD，只有确认处于卡内才创建。
	if err = prepareRecordingTree(ctx, options, device); err != nil {
		return mounted, err
	}
	// 最终只读预检核对实际容量、路径与挂载状态，不能由 mount 返回零值推断全部就绪。
	// 无空间或目录改变仍返回真实错误，后续 Store 不会在错误根目录启动。
	report, err := Probe(options)
	if err != nil {
		return mounted, err
	}
	if !report.Ready {
		return mounted, fmt.Errorf("prepared recording storage unavailable: %s", report.Reason)
	}
	return mounted, nil
}

// recordingMounts 读取本进程有界挂载清单，任何解析失败都阻止准备。
// 不使用上次启动的标记文件作为“现在已挂载”的证据。
func recordingMounts() ([]mount, error) {
	file, err := os.Open("/proc/self/mountinfo")
	if err != nil {
		return nil, err
	}
	// parseMounts 对总字节和每行均有预算，不能使用截断的前半张清单。
	// 文件关闭职责在此收口，返回的记录是独立内存对象，不借用 proc 文件。
	mounts, readErr := parseMounts(file)
	return mounts, errors.Join(readErr, file.Close())
}

// preparedMount 区分安全复用、尚未挂载和必须人工处理的冲突。
// 独立设备身份、整个分区、只读及嵌套检查复用只读预检的规则。
// 额外约束自动模式的文件系统和私有权限，不擅自 remount 现有卷。
func preparedMount(mounts []mount, options Options, device uint64) (bool, error) {
	major, minor := unix.Major(device), unix.Minor(device)
	// 先排除分区另处挂载和目标下所有子挂载，不能以表面路径相同认为独占整个卷。
	// FAT 多挂载可能形成独立缓存，因此即使另一个入口来自同设备也不能接受。
	// 只读预检的选择器随后核对根、设备号及可写性。
	for _, entry := range mounts {
		if entry.major == major && entry.minor == minor && entry.point != options.MountPoint {
			return false, errors.New("recording partition is already mounted elsewhere")
		}
		if beneath(entry.point, options.MountPoint) {
			return false, errors.New("automatic recording mount contains a nested mount")
		}
	}
	selected, reason := selectMount(mounts, options, major, minor)
	// 未挂载是可准备的状态；其他拒绝原因都保留为错误，不能混成同一个 false。
	// 调用者据此区分“允许新建挂载”和“必须停止以保护原状态”。
	if reason == "device_not_mounted" {
		return false, nil
	}
	if reason != "" {
		return false, fmt.Errorf("automatic recording mount refused: %s", reason)
	}
	if selected.kind != "vfat" {
		return false, errors.New("automatic recording mount requires vfat")
	}
	// 已有卷必须与自动创建卷使用相同隔离选项；不以 root 可以访问代替权限检查。
	// noatime 限制读取造成的额外写入，其他三项阻止卡承载可执行/设备权限。
	for _, required := range []string{"nosuid", "nodev", "noexec", "noatime"} {
		if !option(selected.vfsOptions, required) {
			return false, errors.New("recording mount is missing required isolation options")
		}
	}
	// FAT 的文件权限来自超级块掩码，不能只检查创建文件时传入了 0600。
	// 已有挂载缺少私有掩码必须拒绝，不静默修改用户原挂载的权限语义。
	// FAT 元数据错误应使卷转为只读，不能复用被配置为忽略错误继续写入的卷。
	if !option(selected.fsOptions, "errors=remount-ro") {
		return false, errors.New("recording mount must remount read-only on filesystem errors")
	}
	if !mountMask(selected.fsOptions, "fmask", 0177) || !mountMask(selected.fsOptions, "dmask", 0077) {
		return false, errors.New("recording mount does not have private file/directory masks")
	}
	return true, nil
}

// mountMask 按完整键和值解析八进制权限，兼容内核省略前导零。
// 重复或损坏值不能被当作合法私有权限，防止模糊的子串匹配。
func mountMask(options, key string, expected uint64) bool {
	// 按完整键逐项读取，既不接受 fmask2 子串，也不选择重复键中的任意一个。
	// 八进制解析范围固定，空值及十进制伪装不能作为合法权限值。
	seen := false
	for _, entry := range strings.Split(options, ",") {
		value, ok := strings.CutPrefix(entry, key+"=")
		if !ok {
			continue
		}
		if seen {
			return false
		}
		// 权限值不能包含尾部字符，数值相等而格式损坏仍需拒绝。
		// 重复键即使两个值相同也返回失败，避免依赖内核或用户工具的覆盖顺序。
		mask, err := strconv.ParseUint(value, 8, 12)
		if err != nil || mask != expected {
			return false
		}
		seen = true
	}
	return seen
}

// emptyMountPoint 固定一个空目录；不会隐藏已有 NAND 文件或跟随软链接。
// 只允许创建最后一级挂载点，父目录必须已经存在，不能递归制造路径。
// 返回目录 FD 的关闭职责转交调用者，挂载使用此 FD 而不是重解析字符串。
func emptyMountPoint(path string) (directory *os.File, result error) {
	// 父目录必须已经存在且逐级无软链接，不能靠 MkdirAll 扩大 NAND 修改范围。
	// 仅最后一级可能新建，之前已经完成设备和卡身份校验。
	parent, err := openDirectory(filepath.Dir(path))
	if err != nil {
		return nil, fmt.Errorf("open recording mount parent: %w", err)
	}
	// 父 FD 的关闭失败须合并结果；若返回对象尚未移交，则连同对象一起释放。
	// 这样调用者不会在收到 error 后遗失一个仍然打开的空目录句柄。
	defer func() {
		if err := unix.Close(parent); err != nil {
			if directory != nil {
				err = errors.Join(err, directory.Close())
				directory = nil
			}
			result = errors.Join(result, err)
		}
	}()
	// 末级名字仍使用同一安全组件规则，不接受点目录或过长名称。
	// 所有文件检查只读取刚打开的对象，不能用先前路径 stat 代替。
	leaf := filepath.Base(path)
	if !safeLeaf(leaf) {
		return nil, errors.New("invalid automatic recording mount leaf")
	}
	if err = unix.Mkdirat(parent, leaf, 0700); err != nil && !errors.Is(err, unix.EEXIST) {
		return nil, err
	}
	// 新建挂载点的父目录也需提交；失败仍不执行 mount 或清空任何目录。
	if err == nil {
		if err = unix.Fsync(parent); err != nil {
			return nil, err
		}
	}
	// EEXIST 仅表示名字存在，仍需 NOFOLLOW 打开并验证类型、属主和可写权限。
	// 非空目录会在下面拒绝；不递归清理，也不通过隐藏旧文件换取挂载成功。
	fd, err := unix.Openat(parent, leaf, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_CLOEXEC|unix.O_NOFOLLOW, 0)
	if err != nil {
		return nil, err
	}
	file := os.NewFile(uintptr(fd), path)
	// 目录属主必须是准备者，已有目录不能允许其他用户修改。
	// 父目录沿用厂家布局；固定描述符和后续设备校验防止路径被移动后转写 NAND。
	var stat unix.Stat_t
	if err = unix.Fstat(fd, &stat); err != nil || stat.Uid != uint32(os.Geteuid()) || stat.Mode&0022 != 0 {
		file.Close()
		return nil, errors.New("recording mount point has unsafe ownership or permissions")
	}
	// 只取一个条目即可确定非空，不能为此按目录全部文件数分配内存。
	// EOF 才表示确实空目录，其他读取错误一律保守拒绝。
	entries, err := file.ReadDir(1)
	if len(entries) != 0 || err != io.EOF {
		file.Close()
		return nil, errors.New("recording mount point is not an empty directory")
	}
	return file, nil
}

// prepareRecordingTree 只在已核对实际块设备的卷中逐级创建录像目录。
// 每级使用 NOFOLLOW、设备号及挂载代际校验，不修正现有可疑目录权限。
// 创建权限仅所有者可访问；FAT 掩码必须已由 preparedMount 确认。
func prepareRecordingTree(ctx context.Context, options Options, device uint64) (result error) {
	fd, err := openDirectory(options.MountPoint)
	if err != nil {
		return err
	}
	// current 始终拥有一个待关闭目录，进入下一层前关闭上一层，句柄数不随路径深度累积。
	// 延迟关闭读取最终变量，因此即使中途失败也会释放当前层的唯一所有者。
	// 根目录私有性先于第一个 Mkdirat 检查，不能先写后发现权限不符。
	current := os.NewFile(uintptr(fd), options.MountPoint)
	defer func() { result = errors.Join(result, current.Close()) }()
	var stat unix.Stat_t
	if err = unix.Fstat(fd, &stat); err != nil || uint64(stat.Dev) != device || stat.Uid != uint32(os.Geteuid()) || stat.Mode&0077 != 0 {
		return errors.New("recording mount directory changed before creation")
	}
	// 同一设备号的绑定挂载仍可指向不同子树，必须同时固定本次挂载 ID。
	// 此 ID 在后续每一级对照，重新挂载或覆盖目录必须使旧准备失败。
	mountID, err := descriptorMountID(fd)
	if err != nil {
		return err
	}
	// Options 已要求录像根严格位于挂载点下，剩余路径仅作为组件逐级处理。
	// 每个组件仍再次检查安全叶子名，不允许点号、路径分隔或控制字符逃逸。
	relative := strings.TrimPrefix(options.RecordingRoot, options.MountPoint+"/")
	for _, component := range strings.Split(relative, "/") {
		if err = ctx.Err(); err != nil {
			return err
		}
		if !safeLeaf(component) {
			return errors.New("invalid recording directory component")
		}
		// 每层创建前检查取消，收口请求到来后不继续推进新的目录工作。
		// 目录已存在时保持原内容和权限，不能把 EEXIST 当作授权覆盖。
		parent := int(current.Fd())
		if err = unix.Mkdirat(parent, component, 0700); err != nil && !errors.Is(err, unix.EEXIST) {
			return err
		}
		// Mkdirat 成功或 EEXIST 都不代表目录仍是刚刚看到的对象。
		// 只接受随后真正打开的普通目录，打开之后再核对设备、属主、掩码及挂载代际。
		next, err := unix.Openat(parent, component, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_CLOEXEC|unix.O_NOFOLLOW, 0)
		if err != nil {
			return err
		}
		child := os.NewFile(uintptr(next), component)
		childMount, identityErr := descriptorMountID(next)
		statErr := unix.Fstat(next, &stat)
		// 绑定挂载即使设备号相同也不能混用；私有目录不以 chmod 静默修正。
		// child 尚未移交 current 时，任何失败都在这里释放新取得的句柄。
		if identityErr != nil || statErr != nil || childMount != mountID || uint64(stat.Dev) != device || stat.Uid != uint32(os.Geteuid()) || stat.Mode&0077 != 0 {
			child.Close()
			return errors.New("recording directory isolation changed during creation")
		}
		// 目录项先同步再释放父句柄，卡错误必须作为准备失败返回。
		if err = current.Sync(); err != nil {
			child.Close()
			return err
		}
		// 父目录同步成功后才移交 current；关闭失败仍交由统一延迟清理释放新 child。
		// 不会在错误后用绝对路径重新寻找并继续写入。
		closeErr := current.Close()
		current = child
		if closeErr != nil {
			return closeErr
		}
	}
	// 最末级目录同步完成才算准备成功，文件写入器接下来另行取得排他锁。
	// 准备与写入的提交事实分开，尚无媒体时不能向用户报告已有可播放录像。
	return current.Sync()
}
