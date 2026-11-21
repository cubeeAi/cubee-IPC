#!/usr/bin/env python3
"""Prepare a public boot-service bundle; does not include credentials or start services."""
import argparse
import difflib
import hashlib
import json
from pathlib import Path
import shutil
import tarfile

# 公开启动包绑定此前核实的板级脚本与实际应用二进制。
# 固定摘要不等于允许自动部署，生成器只准备待审查文件。
ROOT = Path(__file__).resolve().parent.parent
ORIGINAL_S50 = 'd69a10a9c98ccba67af3b0f975c5a1bc5d648cf6625fbb0a0dd3eb262319f3de'
APP_SHA = '3d1c912c9708ad66504de81ac80b729f828e46caf57b459c6b95c8cb2726ab77'
MEDIA_SHA = '88b8a67b149bc72d4ba232b0a1c12bfcf46ff3888a22abc88a9019a9a1097369'
BASE = '/tmp/cubee-go-check-66ad9641'


# sha 返回文件实际字节的 SHA-256，用于准备阶段校验。
# 不从文件名或版本字符串推导内容身份。
def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


# main 组装公开启动服务包和分离的安装、启用脚本。
# 只对已验证的 64/64 板级脚本生成 DHCP 替换。
# 凭据不进入包，安装入口保持禁用，启用需另行执行。
# 任何源摘要、架构或输出目录前提不满足都会停止。
def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--original-s50', type=Path, required=True)
    parser.add_argument('--output-directory', type=Path, required=True)
    # 只接受显式输入脚本与输出目录。
    args = parser.parse_args()
    # 输入必须为已验证的原始启动文件，输出目录必须全新。
    # 保留原有 staging 内容，避免覆盖待审查或已交付记录。
    if sha(args.original_s50) != ORIGINAL_S50:
        raise SystemExit('S50 differs from the verified 64/64 board profile')
    if args.output_directory.exists():
        raise SystemExit('preserve the previous staging directory; choose a new output')
    # staging 与板端目标路径分离。
    output = args.output_directory
    # 归档中的文件树从 payload 起始。
    tree = output/'payload'
    opt = tree/'opt/cubee'
    etc = tree/'etc/cubee'
    # 按实际部署路径建立公开 payload，路径布局供校验清单复用。
    # 这里仅创建本机 staging 目录，不对板卡文件系统执行安装。
    for p in [opt/'bin', opt/'sbin', opt/'libexec', opt/'share/licenses', etc, tree/'etc/init.d']:
        p.mkdir(parents=True, exist_ok=True)
    # 只使用 ARM 目标目录的实际工具产物。
    binary=ROOT/'build/startup-net-tools/armv7/busybox'
    # 构建记录与 ELF 内容必须相互印证。
    manifest=json.loads((binary.parent/'manifest.json').read_text())
    # 同时检查 manifest 目标、ARM32 ELF 头与实际产物摘要。
    # 不能只凭文件名或编译参数断言架构正确。
    header=binary.read_bytes()[:52]
    if manifest['target']!='armv7' or header[:5]!=b'\x7fELF\x01' or int.from_bytes(header[18:20],'little')!=40:
        raise SystemExit('expected the actual ARM32 network utility')
    if sha(binary) != manifest['sha256']:
        raise SystemExit('network utility differs from its actual build record')
    # 通过校验后才复制网络工具。
    shutil.copyfile(binary,opt/'bin/busybox-net')
    # 只复制明确列出的自有服务脚本，权限按执行器与公共辅助文件区分。
    # runit 和 ipcalc 链接到独立 busybox-net，保留系统原 BusyBox。
    programs=['common.sh','cubee-service','network-run','udhcpc-hook','clock-run','ntp-hook','main-run','service-finish','log-run']
    # 脚本名单显式固定，不打包无关调试文件。
    for name in programs:
        target=opt/('sbin' if name=='cubee-service' else 'libexec')/name
        shutil.copyfile(ROOT/'tools/board-startup'/name,target)
        target.chmod(0o755 if name!='common.sh' else 0o644)
    # 日间滤光片接线属于当前 iTOP 板型，随公开包交付并进入安装摘要。
    daylight = opt/'libexec/daylight-filter.sh'
    shutil.copyfile(ROOT/'boards/hi3516cv610-sc4336p/daylight-filter.sh', daylight)
    daylight.chmod(0o755)
    # 仅为需要的工具创建入口链接。
    for name in ['runsv','runsvdir','sv','svlogd','ipcalc']:
        (opt/'bin'/name).symlink_to('busybox-net')
    (opt/'bin/busybox-net').chmod(0o755)
    # 许可与来源说明随实际使用组件一起交付，不能删除声明绕过许可。
    # runtime 示例不含密钥，目标权限收紧为 0600。
    for p in (ROOT/'licenses/busybox').iterdir():
        if p.is_file(): shutil.copyfile(p,opt/'share/licenses'/p.name)
    # 公开配置样例不携带设备凭据。
    shutil.copyfile(ROOT/'tools/board-startup/runtime.example.conf',etc/'runtime.conf')
    (etc/'runtime.conf').chmod(0o600)
    shutil.copyfile(ROOT/'tools/board-startup/S90cubee',tree/'etc/init.d/S90cubee')
    # Initially disabled. Credentials and all checks must pass before activation.
    (tree/'etc/init.d/S90cubee').chmod(0o644)
    # 只替换唯一匹配的厂家静态网口配置块。
    # 服务未启用时保留原有网络路径，避免未完成安装就失去连接。
    # 原始脚本保留用于差异和摘要。
    old=args.original_s50.read_bytes()
    network=b'ifconfig eth0 192.168.1.222 netmask 255.255.255.0\nroute add default gw 192.168.1.1\n'
    if old.count(network)!=1: raise SystemExit('unexpected vendor network block')
    replacement=b'# DHCP is managed by S90cubee when the verified service is enabled.\nif [ ! -x /etc/init.d/S90cubee ]; then\n    ifconfig eth0 192.168.1.222 netmask 255.255.255.0\n    route add default gw 192.168.1.1\nfi\n'
    # 仅对已确认的唯一网络块替换。
    patched=old.replace(network,replacement)
    (opt/'share/S50_autorun.next').write_bytes(patched)
    # 零上下文差异方便核对实际改动行。
    patch=''.join(difflib.unified_diff(old.decode().splitlines(True),patched.decode().splitlines(True),fromfile='a/etc/init.d/S50_autorun',tofile='b/etc/init.d/S50_autorun',n=0))
    (output/'S50-dhcp.patch').write_text(patch)
    # 文件清单同时绑定现有应用与新增公开服务文件。
    # 符号链接不当作独立文件做摘要，路径使用目标设备绝对位置。
    checks=[(APP_SHA,BASE+'/bin/cubee-ipc'),(MEDIA_SHA,BASE+'/bin/cubee-media')]
    # 摘要顺序固定，便于审查文件清单。
    for p in sorted(tree.rglob('*')):
        if p.is_file() and not p.is_symlink(): checks.append((sha(p),'/' + p.relative_to(tree).as_posix()))
    (etc/'installed-files.sha256').write_text(''.join(digest+'  '+name+'\n' for digest,name in checks))
    # S90 becomes executable only after the private credential was provisioned.
    # 生成的安装脚本先验证 root、原脚本摘要、应用摘要及内核布局。
    # 它备份原始配置、安装公开文件并校验，但始终保持 S90 不可执行。
    # 这些操作只存在于输出文本中，准备阶段不会运行。
    install='''#!/bin/sh
set -eu
umask 077
stage=${1:?public payload directory required}
[ "$(id -u)" = 0 ]
[ ! -e /opt/cubee ] && [ ! -e /etc/cubee ] && [ ! -e /etc/init.d/S90cubee ]
[ "$(sha256sum /etc/init.d/S50_autorun | cut -d ' ' -f1)" = ORIGINAL_S50 ]
[ "$(sha256sum BASE/bin/cubee-ipc | cut -d ' ' -f1)" = APP_SHA ]
case " $(cat /proc/cmdline) " in *" mem=64m "*) ;; *) exit 1;; esac
case " $(cat /proc/cmdline) " in *" ip="*) echo 'Kernel ip= would conflict with managed DHCP' >&2; exit 1;; esac
mkdir /root/cubee-startup-backup-20261117
cp -p /etc/init.d/S50_autorun /root/cubee-startup-backup-20261117/
cp -p /etc/resolv.conf /root/cubee-startup-backup-20261117/
mkdir -p /opt
cp -R "$stage/opt/cubee" /opt/cubee
cp -R "$stage/etc/cubee" /etc/cubee
cp "$stage/etc/init.d/S90cubee" /etc/init.d/S90cubee
chmod 644 /etc/init.d/S90cubee
chown -R 0:0 /opt/cubee /etc/cubee
chmod 700 /etc/cubee
chmod 600 /etc/cubee/runtime.conf /etc/cubee/installed-files.sha256
sha256sum -c /etc/cubee/installed-files.sha256
sync
echo PUBLIC_STARTUP_FILES_INSTALLED_DISABLED
'''
    # 仅替换模板中明确的摘要与基础路径占位符。
    # 不向安装脚本注入私有密钥或平台 Token。
    for name,value in [('ORIGINAL_S50',ORIGINAL_S50),('APP_SHA',APP_SHA),('BASE',BASE)]: install=install.replace(name,value)
    # 安装模板只写文件，不在生成时执行。
    (output/'install-public.sh').write_text(install)
    # 启用脚本与安装脚本分离，先运行服务 check 核对私有凭据与文件。
    # 只为下一次启动启用入口，不切换本轮网络或正在运行的挂测。
    # 模板保存成功也不能报告掉电自动恢复已经验收。
    enable='''#!/bin/sh
set -eu
/opt/cubee/sbin/cubee-service check
[ "$(sha256sum /etc/init.d/S50_autorun | cut -d ' ' -f1)" = ORIGINAL_S50 ]
cp /opt/cubee/share/S50_autorun.next /etc/init.d/.cubee-S50.new
chmod 755 /etc/init.d/.cubee-S50.new
mv /etc/init.d/.cubee-S50.new /etc/init.d/S50_autorun
chmod 755 /etc/init.d/S90cubee
sync
echo STARTUP_ENABLED_FOR_NEXT_BOOT_NO_RUNTIME_NETWORK_OR_CLOCK_CHANGE
'''.replace('ORIGINAL_S50',ORIGINAL_S50)
    # 启用入口单独交付供审查。
    (output/'enable-next-boot.sh').write_text(enable)
    # 归档包含公开 payload 与两份操作脚本。
    # manifest 明确标记未安装、未启用且不含凭据，避免混淆准备与部署。
    bundle=output/'startup-public.tar.gz'
    # 只归档显式公开内容。
    with tarfile.open(bundle,'w:gz') as tar:
        tar.add(tree,arcname='payload')
        tar.add(output/'install-public.sh',arcname='install-public.sh')
        tar.add(output/'enable-next-boot.sh',arcname='enable-next-boot.sh')
    result={'bundleSha256':sha(bundle),'bytes':bundle.stat().st_size,'networkUtilitySha256':sha(binary),'originalS50Sha256':ORIGINAL_S50,'patchedS50Sha256':hashlib.sha256(patched).hexdigest(),'containsCredentials':False,'installed':False,'enabled':False,'network':'DHCP','ntpPeers':['ntp.aliyun.com','ntp1.aliyun.com','ntp2.aliyun.com']}
    (output/'manifest.json').write_text(json.dumps(result,indent=2)+'\n')
    # 结果准确区分准备、安装与启用。
    print(json.dumps(result))


# 导入模块不生成或部署启动包。
if __name__=='__main__': main()