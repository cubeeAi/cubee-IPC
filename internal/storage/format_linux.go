package storage

import (
	"context"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"strconv"
	"strings"
	"time"

	"golang.org/x/sys/unix"
)

// Format 已挂载且身份明确的配置 TF 分区，保留分区表。
// progress 在卸载前冻结旧卷和截止点，在写入完成后登记可验证的新卷。
// 调用方须独占存储控制并关闭录制、读者及待命目录。
func Format(ctx context.Context, options Options, configured *MountIdentity, progress func(string, MountIdentity) error) (Report, error) {
	report, err := Probe(options)
	if err != nil || !ValidVolumeID(report.VolumeID) ||
		(!report.Ready && report.Reason != "no_available_space") {
		return Report{}, errors.New("format requires the configured mounted FAT card")
	}
	if err = ctx.Err(); err != nil {
		return Report{}, err
	}
	// 已打开的块设备描述符同时锚定分区身份和格式化工具的目标。
	fd, err := unix.Open(options.Device, unix.O_RDONLY|unix.O_CLOEXEC|unix.O_NOFOLLOW|unix.O_NONBLOCK, 0)
	if err != nil {
		return Report{}, err
	}
	partition := os.NewFile(uintptr(fd), options.Device)
	defer partition.Close()
	var stat unix.Stat_t
	if err = unix.Fstat(fd, &stat); err != nil || stat.Mode&unix.S_IFMT != unix.S_IFBLK {
		return Report{}, errors.New("format target is not a block partition")
	}
	device := uint64(stat.Rdev)
	old, err := formatIdentity(options, configured, report.VolumeID, device)
	if err != nil {
		return Report{}, err
	}
	if err = verifyCardIdentity(partition, options, old, device); err != nil {
		return Report{}, err
	}
	if info, e := os.Stat("/sbin/mkfs.vfat"); e != nil || !info.Mode().IsRegular() || info.Mode().Perm()&0111 == 0 {
		return Report{}, errors.New("verified FAT formatter is unavailable")
	}
	mounts, err := recordingMounts()
	if err != nil {
		return Report{}, err
	}
	if exists, e := preparedMount(mounts, options, device); e != nil || !exists {
		return Report{}, errors.New("format target mount could not be confirmed")
	}
	if err = progress("formatting", old); err != nil {
		return Report{}, err // 卡外进度未提交时不执行破坏性动作。
	}
	if err = unmountFormatTarget(ctx, options, device); err != nil {
		return Report{}, err
	}
	if err = verifyCardIdentity(partition, options, old, device); err != nil {
		return Report{}, err
	}
	if err = ctx.Err(); err != nil {
		return Report{}, err
	}
	// BusyBox 在板上只支持卷标等固定参数。子进程通过继承的 FD 访问当前分区，
	// 平台数据不会构造命令行、设备路径或工具选项。
	format := exec.CommandContext(ctx, "/sbin/mkfs.vfat", "-n", "CUBEE_REC", "/proc/self/fd/3")
	format.ExtraFiles = []*os.File{partition}
	if err = format.Run(); err != nil {
		return Report{}, fmt.Errorf("format FAT32 partition: %w", err)
	}
	if err = partition.Sync(); err != nil {
		return Report{}, err
	}
	var sector [512]byte
	if _, err = partition.ReadAt(sector[:], 0); err != nil {
		return Report{}, err
	}
	serial, ok := fatVolumeSerial(sector[:])
	if !ok {
		return Report{}, errors.New("formatter did not publish a verifiable FAT serial")
	}
	fresh := old
	fresh.VolumeID = fmt.Sprintf("%08X", serial)
	if err = verifyCardIdentity(partition, options, fresh, device); err != nil {
		return Report{}, err
	}
	// 新卷号先落卡外日志，以便重启可只验证该卷，并允许原录像配置接续挂载。
	if err = progress("verifying", fresh); err != nil {
		return Report{}, err
	}
	return VerifyFormatted(ctx, options, fresh)
}

// VerifyFormatted 重新挂载已明确完成写入的分区，恢复时只复核而无需重复格式化。
func VerifyFormatted(ctx context.Context, options Options, identity MountIdentity) (Report, error) {
	if _, err := Prepare(ctx, options, identity); err != nil {
		return Report{}, err
	}
	report, err := Probe(options)
	if err != nil || !report.Ready || !strings.EqualFold(report.VolumeID, identity.VolumeID) {
		return Report{}, errors.New("formatted volume is not ready")
	}
	return report, nil
}

// formatIdentity 使用已有登记约束，未配置自动挂载时从当前已核验的挂载读取一次内核分区身份。
func formatIdentity(options Options, configured *MountIdentity, volume string, device uint64) (MountIdentity, error) {
	if configured != nil {
		if !strings.EqualFold(configured.VolumeID, volume) {
			return MountIdentity{}, errors.New("format volume differs from configured card")
		}
		identity := *configured
		identity.VolumeID = volume
		return identity, identity.Validate(options)
	}
	a, err := readCardAttributes(options, device)
	if err != nil {
		return MountIdentity{}, err
	}
	first, firstErr := strconv.ParseUint(a.start, 10, 64)
	sectors, sectorsErr := strconv.ParseUint(a.sectors, 10, 64)
	if firstErr != nil || sectorsErr != nil || a.partition != a.expectedPartition {
		return MountIdentity{}, errors.New("format partition geometry unavailable")
	}
	identity := MountIdentity{CardCID: a.cid, VolumeID: volume, StartSector: first, Sectors: sectors}
	return identity, identity.Validate(options)
}

// unmountFormatTarget 只使用正常卸载。短暂读者仍占用目录时有限等待，避免写入活跃文件系统。
func unmountFormatTarget(ctx context.Context, options Options, device uint64) error {
	wait, cancel := context.WithTimeout(ctx, 4*time.Second)
	defer cancel()
	for {
		mounts, err := recordingMounts()
		if err != nil {
			return err
		}
		if exists, e := preparedMount(mounts, options, device); e != nil || !exists {
			return errors.New("format mount changed before unmount")
		}
		if err = wait.Err(); err != nil {
			return err
		}
		err = unix.Unmount(options.MountPoint, 0)
		if !errors.Is(err, unix.EBUSY) {
			if err != nil {
				return err
			}
			mounts, err = recordingMounts()
			if err != nil {
				return err
			}
			if mounted, e := preparedMount(mounts, options, device); e != nil || mounted {
				return errors.New("format mount remains visible")
			}
			return nil
		}
		timer := time.NewTimer(200 * time.Millisecond)
		select {
		case <-wait.Done():
			timer.Stop()
			return unix.EBUSY
		case <-timer.C:
		}
	}
}
