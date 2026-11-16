#!/usr/bin/env python3
"""Prepare a public boot-service bundle; does not include credentials or start services."""
import argparse
import difflib
import hashlib
import json
from pathlib import Path
import shutil
import tarfile

ROOT = Path(__file__).resolve().parent.parent
ORIGINAL_S50 = 'd69a10a9c98ccba67af3b0f975c5a1bc5d648cf6625fbb0a0dd3eb262319f3de'
APP_SHA = '3d1c912c9708ad66504de81ac80b729f828e46caf57b459c6b95c8cb2726ab77'
MEDIA_SHA = '88b8a67b149bc72d4ba232b0a1c12bfcf46ff3888a22abc88a9019a9a1097369'
BASE = '/tmp/cubee-go-check-66ad9641'


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--original-s50', type=Path, required=True)
    parser.add_argument('--output-directory', type=Path, required=True)
    args = parser.parse_args()
    if sha(args.original_s50) != ORIGINAL_S50:
        raise SystemExit('S50 differs from the verified 64/64 board profile')
    if args.output_directory.exists():
        raise SystemExit('preserve the previous staging directory; choose a new output')
    output = args.output_directory
    tree = output/'payload'
    opt = tree/'opt/cubee'
    etc = tree/'etc/cubee'
    for p in [opt/'bin', opt/'sbin', opt/'libexec', opt/'share/licenses', etc, tree/'etc/init.d']:
        p.mkdir(parents=True, exist_ok=True)
    binary=ROOT/'build/startup-net-tools/armv7/busybox'
    manifest=json.loads((binary.parent/'manifest.json').read_text())
    header=binary.read_bytes()[:52]
    if manifest['target']!='armv7' or header[:5]!=b'\x7fELF\x01' or int.from_bytes(header[18:20],'little')!=40:
        raise SystemExit('expected the actual ARM32 network utility')
    if sha(binary) != manifest['sha256']:
        raise SystemExit('network utility differs from its actual build record')
    shutil.copyfile(binary,opt/'bin/busybox-net')
    programs=['common.sh','cubee-service','network-run','udhcpc-hook','clock-run','ntp-hook','main-run','service-finish','log-run']
    for name in programs:
        target=opt/('sbin' if name=='cubee-service' else 'libexec')/name
        shutil.copyfile(ROOT/'tools/board-startup'/name,target)
        target.chmod(0o755 if name!='common.sh' else 0o644)
    for name in ['runsv','runsvdir','sv','svlogd','ipcalc']:
        (opt/'bin'/name).symlink_to('busybox-net')
    (opt/'bin/busybox-net').chmod(0o755)
    for p in (ROOT/'licenses/busybox').iterdir():
        if p.is_file(): shutil.copyfile(p,opt/'share/licenses'/p.name)
    shutil.copyfile(ROOT/'tools/board-startup/runtime.example.conf',etc/'runtime.conf')
    (etc/'runtime.conf').chmod(0o600)
    shutil.copyfile(ROOT/'tools/board-startup/S90cubee',tree/'etc/init.d/S90cubee')
    # Initially disabled. Credentials and all checks must pass before activation.
    (tree/'etc/init.d/S90cubee').chmod(0o644)
    old=args.original_s50.read_bytes()
    network=b'ifconfig eth0 192.168.1.222 netmask 255.255.255.0\nroute add default gw 192.168.1.1\n'
    if old.count(network)!=1: raise SystemExit('unexpected vendor network block')
    replacement=b'# DHCP is managed by S90cubee when the verified service is enabled.\nif [ ! -x /etc/init.d/S90cubee ]; then\n    ifconfig eth0 192.168.1.222 netmask 255.255.255.0\n    route add default gw 192.168.1.1\nfi\n'
    patched=old.replace(network,replacement)
    (opt/'share/S50_autorun.next').write_bytes(patched)
    patch=''.join(difflib.unified_diff(old.decode().splitlines(True),patched.decode().splitlines(True),fromfile='a/etc/init.d/S50_autorun',tofile='b/etc/init.d/S50_autorun',n=0))
    (output/'S50-dhcp.patch').write_text(patch)
    checks=[(APP_SHA,BASE+'/bin/cubee-ipc'),(MEDIA_SHA,BASE+'/bin/cubee-media')]
    for p in sorted(tree.rglob('*')):
        if p.is_file() and not p.is_symlink(): checks.append((sha(p),'/' + p.relative_to(tree).as_posix()))
    (etc/'installed-files.sha256').write_text(''.join(digest+'  '+name+'\n' for digest,name in checks))
    # S90 becomes executable only after the private credential was provisioned.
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
    for name,value in [('ORIGINAL_S50',ORIGINAL_S50),('APP_SHA',APP_SHA),('BASE',BASE)]: install=install.replace(name,value)
    (output/'install-public.sh').write_text(install)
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
    (output/'enable-next-boot.sh').write_text(enable)
    bundle=output/'startup-public.tar.gz'
    with tarfile.open(bundle,'w:gz') as tar:
        tar.add(tree,arcname='payload')
        tar.add(output/'install-public.sh',arcname='install-public.sh')
        tar.add(output/'enable-next-boot.sh',arcname='enable-next-boot.sh')
    result={'bundleSha256':sha(bundle),'bytes':bundle.stat().st_size,'networkUtilitySha256':sha(binary),'originalS50Sha256':ORIGINAL_S50,'patchedS50Sha256':hashlib.sha256(patched).hexdigest(),'containsCredentials':False,'installed':False,'enabled':False,'network':'DHCP','ntpPeers':['ntp.aliyun.com','ntp1.aliyun.com','ntp2.aliyun.com']}
    (output/'manifest.json').write_text(json.dumps(result,indent=2)+'\n')
    print(json.dumps(result))


if __name__=='__main__': main()