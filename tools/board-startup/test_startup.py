#!/usr/bin/env python3
"""Root-only isolated integration tests; never changes host networking or clock."""
import hashlib
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[2]
BB = ROOT / 'build/startup-net-tools/host/busybox'

class StartupTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='cubee-startup-')
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.prefix, self.etc, self.run = [self.root / n for n in ('opt', 'etc', 'run')]
        self.lib = self.prefix / 'libexec'
        for p in [self.lib, self.prefix/'sbin', self.prefix/'bin', self.etc, self.run, self.root/'mock', self.root/'sys/class/net/eth0', self.root/'proc/umap']:
            p.mkdir(parents=True, exist_ok=True)
        self.etc.chmod(0o700)
        for p in (ROOT/'tools/board-startup').iterdir():
            if not p.is_file(): continue
            if p.name in ['net-tools.config','runtime.example.conf','test_startup.py'] or p.suffix=='.md': continue
            target = self.prefix/'sbin'/p.name if p.name=='cubee-service' else self.lib/p.name
            shutil.copyfile(p,target); target.chmod(0o700)
        shutil.copyfile(BB, self.prefix/'bin/busybox-net'); (self.prefix/'bin/busybox-net').chmod(0o700)
        for name in ['runsv','sv','svlogd','ipcalc']:
            (self.prefix/'bin'/name).symlink_to('busybox-net')
        (self.root/'sys/class/net/eth0/carrier').write_text('1\n')
        (self.root/'proc/uptime').write_text('100.00 0.00\n')
        (self.root/'proc/cmdline').write_text('console=test mem=64m\n')
        (self.root/'proc/umap/media-mem').write_text('test fixture\n')
        self.config = (ROOT/'tools/board-startup/runtime.example.conf').read_text()
        self.config += f'\nCUBEE_RESOLV={self.root}/resolv.conf\nCUBEE_MAIN_PID={self.run}/main.pid\nCUBEE_APP={Path("/usr/bin/sleep").resolve()}\nCUBEE_APP_CONFIG={self.root}/app.json\nCUBEE_FAILURE_LIMIT=3\nCUBEE_RESTART_DELAY=1\n'
        self.config += f'CUBEE_MEDIA_RUN={self.run}/media\n'
        self.write_config()
        self.addCleanup(self.cleanup_manager)
        (self.etc/'device-secret').write_text('test-only-credential\n'); (self.etc/'device-secret').chmod(0o600)
        (self.root/'app.json').write_text('{}\n')
        (self.etc/'installed-files.sha256').write_text(hashlib.sha256(BB.read_bytes()).hexdigest()+'  '+str(self.prefix/'bin/busybox-net')+'\n')
        self.env = {**os.environ,'CUBEE_PREFIX':str(self.prefix),'CUBEE_ETC':str(self.etc),'CUBEE_RUN':str(self.run),'CUBEE_PROC':str(self.root/'proc'),'CUBEE_SYS':str(self.root/'sys'),'CUBEE_SYSTEM_PATH':str(self.root/'mock')+':/usr/sbin:/usr/bin:/sbin:/bin','FIXTURE_ROOT':str(self.root)}
        self.mock('ifconfig','#!/bin/sh\nprintf unexpected > "$FIXTURE_ROOT/ifconfig.called"\nexit 1\n')
        self.mock('ip', '''#!/bin/sh
printf '%s\\n' "$*" >> "$FIXTURE_ROOT/ip.calls"
case "$*" in '-o -4 addr show dev eth0') cat "$FIXTURE_ROOT/current-address";; esac
''')
        self.mock('date','#!/bin/sh\ncat "$FIXTURE_ROOT/epoch"\n')
        self.mock('hwclock','#!/bin/sh\nprintf "%s\\n" "$*" >> "$FIXTURE_ROOT/rtc.calls"\n')
        (self.root/'epoch').write_text('1794848000\n')
        (self.root/'current-address').write_text('2: eth0 inet 192.0.2.10/24 brd 192.0.2.255 scope global eth0\n')
        (self.root/'resolv.conf').write_text('nameserver 192.0.2.53\n')

    def cleanup_manager(self):
        file=self.run/'runsvdir.pid'
        if not file.exists(): return
        pid=int(file.read_text())
        try: args=Path(f'/proc/{pid}/cmdline').read_bytes().split(b'\0')
        except OSError: return
        if str(self.run/'services').encode() not in args: return
        parent={}
        for path in Path('/proc').glob('[0-9]*/status'):
            try:
                value=next(line for line in path.read_text().splitlines() if line.startswith('PPid:'))
                parent[int(path.parent.name)]=int(value.split()[1])
            except (OSError,StopIteration): pass
        targets=[pid]
        for ancestor in targets:
            targets.extend(child for child,ppid in parent.items() if ppid==ancestor and child not in targets)
        for target in reversed(targets):
            try: os.kill(target,signal.SIGTERM)
            except ProcessLookupError: pass

    def write_config(self):
        (self.etc/'runtime.conf').write_text(self.config); (self.etc/'runtime.conf').chmod(0o600)

    def mock(self,name,body):
        p=self.root/'mock'/name; p.write_text(body); p.chmod(0o700)

    def call(self,name,*args,env=None):
        path=self.prefix/'sbin'/name if name=='cubee-service' else self.lib/name
        return subprocess.run([str(BB),'ash',str(path),*args],env={**self.env,**(env or {})},capture_output=True,text=True,timeout=8)

    def test_shell_syntax_and_64bit_math(self):
        for p in self.lib.iterdir():
            result=subprocess.run([str(BB),'ash','-n',str(p)],capture_output=True,text=True)
            self.assertEqual(result.returncode,0,result.stderr)
        result=subprocess.check_output([str(BB),'ash','-c','printf "%s" "$((4102444800+1))"'],text=True)
        self.assertEqual(result,'4102444801')

    def test_check_and_credential_permissions(self):
        result=self.call('cubee-service','check'); self.assertEqual(result.returncode,0,result.stderr)
        (self.etc/'device-secret').chmod(0o644)
        result=self.call('cubee-service','check'); self.assertNotEqual(result.returncode,0)
        self.assertNotIn('test-only-credential',result.stdout+result.stderr)

    def test_existing_process_is_not_restarted_and_no_network_action(self):
        process=subprocess.Popen(['/usr/bin/sleep','60'],start_new_session=True)
        self.addCleanup(lambda: process.poll() is None and (process.terminate(),process.wait(timeout=3)))
        (self.run/'main.pid').write_text(str(process.pid)+'\n')
        self.env['CUBEE_PROC']='/proc'
        result=self.call('cubee-service','start')
        self.assertEqual(result.returncode,0,result.stderr)
        self.assertIn('preserved',result.stdout)
        self.assertIsNone(process.poll())
        self.assertFalse((self.run/'services').exists())
        self.assertFalse((self.root/'ip.calls').exists())
        self.assertFalse((self.root/'rtc.calls').exists())

    def lease(self,**kwargs):
        return {'interface':'eth0','ip':'192.0.2.10','subnet':'255.255.255.0','router':'192.0.2.1','dns':'192.0.2.53',**kwargs}

    def test_dhcp_bound_and_same_lease_renew_does_not_flush_address(self):
        result=self.call('udhcpc-hook','bound',env=self.lease())
        self.assertEqual(result.returncode,0,result.stderr)
        self.assertEqual((self.run/'network.ready').read_text(),'192.0.2.10/24\n')
        calls=(self.root/'ip.calls').read_text()
        self.assertNotIn('flush',calls); self.assertNotIn('addr add',calls)
        before=(self.root/'resolv.conf').stat().st_mtime_ns
        result=self.call('udhcpc-hook','renew',env=self.lease())
        self.assertEqual(result.returncode,0,result.stderr)
        self.assertEqual((self.root/'resolv.conf').stat().st_mtime_ns,before)

    def test_dhcp_change_and_invalid_inputs_before_mutation(self):
        for override in [{'ip':'1.2.3.4;id'}, {'subnet':'255.0.255.0'}, {'router':'127.0.0.1'}, {'dns':'8.8.8.8\nnameserver injected'}, {'interface':'wlan0'}, {'ip':'0.0.0.0'}, {'ip':'224.0.0.1'}]:
            with self.subTest(override=override):
                result=self.call('udhcpc-hook','bound',env=self.lease(**override))
                self.assertNotEqual(result.returncode,0)
                if (self.root/'ip.calls').exists():
                    self.assertNotIn('addr flush',(self.root/'ip.calls').read_text())
        result=self.call('udhcpc-hook','bound',env=self.lease(ip='192.0.2.11'))
        self.assertEqual(result.returncode,0,result.stderr)
        calls=(self.root/'ip.calls').read_text()
        self.assertIn('-4 addr flush dev eth0',calls)
        self.assertIn('addr add 192.0.2.11/24 dev eth0',calls)
        result=self.call('udhcpc-hook','deconfig',env={'interface':'eth0'})
        self.assertEqual(result.returncode,0,result.stderr)
        self.assertFalse((self.run/'network.ready').exists())

    def test_unsynchronized_time_never_marks_ready(self):
        result=self.call('ntp-hook','stratum',env={'stratum':'16'})
        self.assertEqual(result.returncode,0)
        self.assertFalse((self.run/'clock.ready').exists())
        (self.root/'epoch').write_text('123\n')
        result=self.call('ntp-hook','bootstrap')
        self.assertNotEqual(result.returncode,0)
        self.assertFalse((self.run/'clock.ready').exists())

    def test_ntp_updates_rtc_and_floor_at_most_daily(self):
        result=self.call('ntp-hook','bootstrap');self.assertEqual(result.returncode,0,result.stderr)
        self.assertTrue((self.run/'clock.ready').exists())
        self.assertEqual((self.root/'rtc.calls').read_text().splitlines(),['-w -u'])
        result=self.call('ntp-hook','periodic',env={'stratum':'2'});self.assertEqual(result.returncode,0,result.stderr)
        self.assertEqual(len((self.root/'rtc.calls').read_text().splitlines()),1)
        (self.root/'epoch').write_text('1794934401\n')
        result=self.call('ntp-hook','periodic',env={'stratum':'2'});self.assertEqual(result.returncode,0,result.stderr)
        self.assertEqual(len((self.root/'rtc.calls').read_text().splitlines()),2)
        self.assertEqual((self.etc/'time-floor').stat().st_mode & 0o777,0o600)

    def test_fatal_main_exit_is_not_retried(self):
        self.check_restart_behavior(1, 1)

    def test_restart_budget_actually_stops_busybox_runsv(self):
        self.check_restart_behavior(0, 3)

    def check_restart_behavior(self, exit_code, expected_attempts):
        directory=self.run/'services/main'; (directory/'log').mkdir(parents=True)
        (self.run/'logs/main').mkdir(parents=True)
        (self.run/'logs/main/config').write_text('s4096\nn2\n')
        for name,source in [('finish','service-finish'),('log/run','log-run')]: (directory/name).symlink_to(self.lib/source)
        (directory/'run').write_text(f'#!/bin/sh\nprintf "attempt\\n" >> attempts\nprintf "100\\n" > started\nexit {exit_code}\n');(directory/'run').chmod(0o700)
        process=subprocess.Popen([str(self.prefix/'bin/busybox-net'),'runsv',str(directory)],env=self.env,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,start_new_session=True)
        def cleanup():
            try: os.killpg(process.pid,signal.SIGTERM)
            except ProcessLookupError: pass
            try: process.wait(timeout=2)
            except subprocess.TimeoutExpired: os.killpg(process.pid,signal.SIGKILL);process.wait(timeout=2)
        self.addCleanup(cleanup)
        deadline=time.monotonic()+12
        while time.monotonic()<deadline and not (directory/'down').exists():time.sleep(.1)
        self.assertTrue((directory/'down').exists())
        self.assertEqual(len((directory/'attempts').read_text().splitlines()),expected_attempts)
        time.sleep(1.5)
        self.assertEqual(len((directory/'attempts').read_text().splitlines()),expected_attempts)

    def test_main_waits_for_network_and_clock_before_loading_credentials(self):
        app=self.root/'fixture-app'
        app.write_text('#!/bin/sh\nprintf started > "$FIXTURE_ROOT/app.started"\n[ -n "$CUBEE_DEVICE_SECRET" ]\n')
        app.chmod(0o700)
        self.config+=f'\nCUBEE_APP={app}\n';self.write_config()
        self.mock('pidof','#!/bin/sh\nexit 1\n')
        process=subprocess.Popen([str(BB),'ash',str(self.lib/'main-run')],env=self.env,cwd=self.root,stdout=subprocess.PIPE,stderr=subprocess.PIPE,start_new_session=True)
        def cleanup():
            if process.poll() is None:
                os.killpg(process.pid,signal.SIGTERM);process.wait(timeout=3)
            process.stdout.close();process.stderr.close()
        self.addCleanup(cleanup)
        time.sleep(.2);self.assertFalse((self.root/'app.started').exists())
        (self.run/'network.ready').write_text('192.0.2.10/24\n')
        time.sleep(.2);self.assertFalse((self.root/'app.started').exists())
        (self.run/'clock.ready').write_text('1794848000\n')
        stdout,stderr=process.communicate(timeout=4)
        self.assertEqual(process.returncode,0,stderr.decode())
        self.assertTrue((self.root/'app.started').exists())
        self.assertNotIn(b'test-only-credential',stdout+stderr)

    def test_clock_bootstrap_uses_target_supported_timeout_flags(self):
        (self.run/'network.ready').write_text('192.0.2.10/24\n')
        self.mock('timeout','#!/bin/sh\nprintf "%s\\n" "$*" > "$FIXTURE_ROOT/timeout.calls"\nexit 1\n')
        process=subprocess.Popen([str(BB),'ash',str(self.lib/'clock-run')],env=self.env,cwd=self.root,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,start_new_session=True)
        try:
            deadline=time.monotonic()+2
            while not (self.root/'timeout.calls').exists() and time.monotonic()<deadline: time.sleep(.05)
            call=(self.root/'timeout.calls').read_text()
            self.assertIn('-s KILL 90',call);self.assertNotIn('-k ',call)
            self.assertFalse((self.run/'clock.ready').exists())
        finally:
            os.killpg(process.pid,signal.SIGTERM);process.wait(timeout=3)

    def test_log_rotation_is_bounded(self):
        directory=self.run/'log-rotation';directory.mkdir()
        (directory/'config').write_text('s131072\nn3\n')
        process=subprocess.Popen([str(BB),'svlogd',str(directory)],stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE)
        stdout,stderr=process.communicate((('x'*127+'\n')*12000).encode(),timeout=15)
        self.assertEqual(process.returncode,0,stderr.decode())
        logs=[p for p in directory.iterdir() if p.name=='current' or p.name.startswith('@')]
        self.assertLessEqual(len(logs),4)
        self.assertLessEqual(sum(p.stat().st_size for p in logs),600000)

if __name__=='__main__':
    if os.geteuid()!=0: raise SystemExit('Use an isolated root test context; real network and clock are mocked')
    unittest.main(verbosity=2)