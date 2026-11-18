#!/usr/bin/env python3
"""Build pinned standard Opus for the C media layer; never installs on the board."""
# 编解码只在 C 层执行，本脚本不改变 Go 依赖或运行中的板端产物。
# 下载、源码和构建均位于忽略目录，原版许可随源码保留。
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tarfile
import urllib.request

# SHA-256 来自 Xiph 的 1.5.2 发布页，不以文件名替代完整性检查。
VERSION = '1.5.2'
SHA256 = '65c1d2f78b9f2fb20082c38cbe47c951ad5839345876e46941612ee87f9a7ce1'
URL = f'https://downloads.xiph.org/releases/opus/opus-{VERSION}.tar.gz'
ROOT = Path(__file__).resolve().parents[1]

# run 只执行明确的参数数组，日志归当前构建目录，不拼接 shell 命令。
# 失败立即停止，不能写出成功清单。
def run(argv, cwd, env, log):
    subprocess.run(argv, cwd=cwd, env=env, stdout=log, stderr=subprocess.STDOUT, check=True)

# main 选择主机或匹配 ARM 工具链，二者输出互相隔离。
# 主机回归的 codec 成功不能冒充实板采播验证。
# main 不安装到板卡。
# 下载源固定为官方发布归档。
# 版本与摘要在源码中固定。
# 不同架构使用独立安装前缀。
def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--target', choices=['host', 'armv7'], default='armv7')
    args = parser.parse_args()
    cache = ROOT / 'downloads' / f'opus-{VERSION}.tar.gz'
    source = ROOT / 'third_party' / f'opus-{VERSION}'
    output = ROOT / 'build/audio-opus' / args.target
    prefix = output / 'install'
    output.mkdir(parents=True, exist_ok=True)
    cache.parent.mkdir(parents=True, exist_ok=True)
    if not cache.exists():
        # 有界下载到临时文件，校验通过前不解压、不运行构建入口。
        # 不读取平台密钥，不引入隐式服务或远程统计。
        temporary = cache.with_suffix('.part')
        with urllib.request.urlopen(URL, timeout=60) as response, temporary.open('wb') as dest:
            total = 0
            while chunk := response.read(65536):
                total += len(chunk)
                if total > 16 * 1024 * 1024:
                    raise RuntimeError('Opus archive exceeds download budget')
                dest.write(chunk)
        temporary.replace(cache)
    # 即使复用本地缓存仍核对，损坏包不会进入编译链。
    if hashlib.sha256(cache.read_bytes()).hexdigest() != SHA256:
        raise RuntimeError('Pinned Opus archive SHA-256 mismatch')
    if not source.exists():
        source.parent.mkdir(parents=True, exist_ok=True)
        with tarfile.open(cache, 'r:gz') as archive:
            # 拒绝绝对路径/越界链接；Python 的 data 过滤器继续检查链接目标。
            for member in archive:
                parts = Path(member.name).parts
                if not parts or parts[0] != f'opus-{VERSION}' or '..' in parts:
                    raise RuntimeError('Unexpected Opus archive path')
            archive.extractall(source.parent, filter='data')
    # 只继承开发机构建环境。
    # 不会读取设备私有配置。
    # 编译器路径由目标明确选择。
    env = os.environ.copy()
    configure = [str(source / 'configure'), f'--prefix={prefix}', '--enable-fixed-point',
                 '--disable-float-api', '--disable-asm', '--disable-rtcd', '--disable-intrinsics',
                 '--disable-shared', '--enable-static', '--disable-extra-programs', '--disable-doc']
    if args.target == 'armv7':
        # 使用厂家 GCC 的原始 ABI，不混用系统 ARM 编译器。
        tool = ROOT / 'third_party/toolchains/gcc-20250305-arm-v01c02-linux-musleabi/arm-v01c02-linux-musleabi-gcc/bin/arm-v01c02-linux-musleabi-'
        for variable, suffix in [('CC', 'gcc'), ('AR', 'ar'), ('RANLIB', 'ranlib')]:
            env[variable] = str(tool) + suffix
        configure += ['--host=arm-linux-musleabi']
    else:
        # 显式清除调用者的交叉前缀，防止主机测试误产 ARM 文件。
        env.update(CC='cc', AR='ar', RANLIB='ranlib')
    # 原版源码不作补丁；独立构建目录保存生成文件。
    env['CFLAGS'] = '-Os -ffunction-sections -fdata-sections'
    # 输出只使用静态库。
    # 上游 COPYING 原样保留。
    # 原版源码不修改构建参数。
    # 构建失败不生成成功清单。
    library = prefix / 'lib/libopus.a'
    with (output / 'build.log').open('w') as log:
        run(configure, output, env, log)
        run(['make', '-j2'], output, env, log)
        run(['make', 'install'], output, env, log)
    # 清单只表示本次静态库构建完成，不声明硬件或 AEC 能力。
    # 摘要记录实际生成文件。
    # 许可证文件随分发材料保留。
    # 没有运行硬件就不声明声学效果。
    # 同一版本不保证不同架构库摘要相同。
    manifest = dict(version=VERSION, url=URL, archiveSha256=SHA256, target=args.target,
                    librarySha256=hashlib.sha256(library.read_bytes()).hexdigest(),
                    license='BSD-3-Clause; see upstream COPYING and patent grant', fixedPoint=True)
    (output / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
    print(json.dumps(manifest, indent=2))

# 直接执行才下载和构建；导入不会安装依赖或访问板卡。
if __name__ == '__main__':
    main()
