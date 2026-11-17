#!/usr/bin/env python3
"""Root-only isolated integration tests; never changes host networking or clock."""
# 这套测试的 root 权限用于模拟属主检查，不让替身操作真实设备。
# 所有可变状态以临时根目录为边界，避免读取生产配置和凭据。
# 保留真实监督器与日志器，用于验证管道、信号和子进程回收。
# 网络和 RTC 记录由替身产生，结果不等同于真实板端联调。
# 超时和进程身份核对约束清理范围，失败用例也必须能够结束。
# 样例凭据只用于验证传递与隐藏，不应替换成真实设备密钥。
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

# StartupTests 在私有临时目录验证启动脚本，避免接触生产配置。
# 真实 BusyBox 提供 shell、监督器与轮转器，网络和时钟命令用替身。
# 测试凭据固定为无效样例，既不读取工作区密钥，也不连接平台。
# 进程清理只针对各用例创建的会话或可核对的服务树。
class StartupTests(unittest.TestCase):
    # setUp 为每个用例新建文件系统视图，避免状态在用例之间共享。
    # 私有目录和配置权限模拟设备上的 root 约束。
    # 安装脚本副本而非运行仓库文件，防止测试改写源码。
    # 链接真实 BusyBox applet，以覆盖实际分发和 shell 行为。
    # 伪 proc/sys 提供内存布局、时间和链路，不需要改真实内核。
    # 命令替身位于单独 PATH；即使错误启动网络脚本也不能改主机接口。
    # 临时配置只指向本用例目录，写入和回收顺序由测试负责。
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

    # cleanup_manager 只清理由本用例创建并留有 PID 的管理器。
    # 先核对进程参数中的唯一服务目录，防止碰到被复用的 PID。
    # 读取父子关系形成局部服务树，不按进程名批量发送信号。
    # 反向终止子进程再终止父进程，避免测试遗留监督器。
    # 进程在采样之间正常退出时允许忽略找不到进程的结果。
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

    # write_config 保存本用例的运行配置，并恢复生产要求的私有权限。
    # 单独的密钥数据不混入配置，权限错误由对应负例显式制造。
    # 每次修改配置后复写同一路径，模拟脚本重新读取配置的行为。
    def write_config(self):
        (self.etc/'runtime.conf').write_text(self.config); (self.etc/'runtime.conf').chmod(0o600)

    # mock 把受控命令替身安装到私有 PATH 中。
    # 调用名和脚本正文只来自测试本身，不使用设备下发内容。
    # 替身文件可执行但作用范围仍为本用例，避免主机网络和时间变动。
    def mock(self,name,body):
        p=self.root/'mock'/name; p.write_text(body); p.chmod(0o700)

    # call 使用同配置 BusyBox ash 执行被测入口。
    # 额外环境只覆盖当前用例需要的 DHCP 或校时变量。
    # 标准输出与标准错误分别捕获，便于检查日志接线是否正确。
    # 八秒超时约束单次调用，异常不能让整组测试无限等待。
    def call(self,name,*args,env=None):
        path=self.prefix/'sbin'/name if name=='cubee-service' else self.lib/name
        return subprocess.run([str(BB),'ash',str(path),*args],env={**self.env,**(env or {})},capture_output=True,text=True,timeout=8)

    # test_shell_syntax_and_64bit_math 检查安装后的脚本副本。
    # 只做 shell 解析，不执行可能改变网络或时间的入口。
    # 大于有符号 32 位范围的算术用于暴露目标配置缺失。
    # 结果按完整十进制字符串核对，不用主机整数代替 shell 运算。
    def test_shell_syntax_and_64bit_math(self):
        for p in self.lib.iterdir():
            result=subprocess.run([str(BB),'ash','-n',str(p)],capture_output=True,text=True)
            self.assertEqual(result.returncode,0,result.stderr)
        result=subprocess.check_output([str(BB),'ash','-c','printf "%s" "$((4102444800+1))"'],text=True)
        self.assertEqual(result,'4102444801')

    # test_check_and_credential_permissions 先验证合法安装条件。
    # 随后放宽样例密钥权限，要求检查立即拒绝该配置。
    # 返回失败还不够，输出中也不能出现样例密钥内容。
    # 仅修改临时文件权限，不使用或展示真实设备凭据。
    def test_check_and_credential_permissions(self):
        result=self.call('cubee-service','check'); self.assertEqual(result.returncode,0,result.stderr)
        (self.etc/'device-secret').chmod(0o644)
        result=self.call('cubee-service','check'); self.assertNotEqual(result.returncode,0)
        self.assertNotIn('test-only-credential',result.stdout+result.stderr)

    # test_existing_process_is_not_restarted_and_no_network_action 模拟已有手工进程。
    # 使用本用例创建的 sleep 代表匹配的执行文件与 PID。
    # 该用例改读真实 proc，仅用于核对这个已知子进程。
    # 调用 start 后必须保留进程，且不能创建新的服务树。
    # 接口和 RTC 替身没有调用记录，证明保护分支先于环境变更。
    # 清理只终止本用例创建的 sleep，不干预其他进程。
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

    # lease 构造保留测试网段中的合法租约，不代表生产地址。
    # 单个用例可覆盖指定字段，集中验证恶意和异常输入。
    # 返回普通环境变量字典，交给事件钩子的真实解析逻辑处理。
    def lease(self,**kwargs):
        return {'interface':'eth0','ip':'192.0.2.10','subnet':'255.255.255.0','router':'192.0.2.1','dns':'192.0.2.53',**kwargs}

    # test_dhcp_bound_and_same_lease_renew_does_not_flush_address 验证相同租约。
    # 首次事件应生成就绪地址，但不能撤销已经相同的接口地址。
    # 续租重用原配置，避免短暂断网影响现有观看。
    # DNS 文件的纳秒修改时间必须不变，覆盖不必要的 NAND 写入。
    # 接口动作由替身记录，整个过程不会改变主机地址。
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

    # test_dhcp_change_and_invalid_inputs_before_mutation 覆盖租约信任边界。
    # 命令分隔符、非连续掩码、回环网关和 DNS 换行都必须拒绝。
    # 错误接口、无效主机地址及组播地址也不能成为网络配置。
    # 所有外部字段验证完成之前，不应出现清空地址动作。
    # 合法的新地址则必须先撤旧再安装新地址，事件顺序要有记录。
    # 最后失去租约要清除就绪标记，使主控启动重新受到门控。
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

    # test_unsynchronized_time_never_marks_ready 验证未同步时的失败路径。
    # stratum=16 不代表有效授时，即使回调成功返回也不能放行。
    # 接着把系统时间替身设为明显过旧的值，覆盖首次校时检查。
    # 过旧时间必须失败且不创建就绪文件，不能伪造同步成功。
    def test_unsynchronized_time_never_marks_ready(self):
        result=self.call('ntp-hook','stratum',env={'stratum':'16'})
        self.assertEqual(result.returncode,0)
        self.assertFalse((self.run/'clock.ready').exists())
        (self.root/'epoch').write_text('123\n')
        result=self.call('ntp-hook','bootstrap')
        self.assertNotEqual(result.returncode,0)
        self.assertFalse((self.run/'clock.ready').exists())

    # test_ntp_updates_rtc_and_floor_at_most_daily 通过命令记录核对 RTC 写入。
    # 首次有效同步生成就绪状态，允许一次 RTC 和时间下限持久化。
    # 同一日内的正常周期回调只更新就绪状态，不反复写硬件时钟。
    # 推进替身时间超过一天后，才允许下一次持久化写入。
    # 时间下限文件必须维持私有权限，不能因替换操作放宽。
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

    # test_fatal_main_exit_is_not_retried 把主控非零退出视为致命故障。
    # 只允许执行一次，随后应保持 down，避免错误鉴权被快速重试。
    # 共享监督器用例同时验证诊断消息实际进入轮转日志。
    def test_fatal_main_exit_is_not_retried(self):
        self.check_restart_behavior(1, 1)

    # test_restart_budget_actually_stops_busybox_runsv 验证可重试退出的上限。
    # 模拟意外正常退出，允许三次后应停止，而不是每秒无限派生。
    # 停用标记出现后继续观察，确认控制 FIFO 已实际改变监督器状态。
    def test_restart_budget_actually_stops_busybox_runsv(self):
        self.check_restart_behavior(0, 3)

    # check_restart_behavior 使用真实 runsv 和日志子服务测试状态转换。
    # run 替身只记录次数并退出，不启动主控、网络或摄像头。
    # 退出码与期望次数由调用者提供，区分致命与可重试故障。
    # 服务配置、计数、FIFO 和日志全部留在本用例运行目录。
    # 等待上限只约束测试，不通过杀死服务制造预期的 down 结果。
    # 停用后再等待一段时间，用次数稳定性检测意外重新启动。
    def check_restart_behavior(self, exit_code, expected_attempts):
        directory=self.run/'services/main'; (directory/'log').mkdir(parents=True)
        (self.run/'logs/main').mkdir(parents=True)
        (self.run/'logs/main/config').write_text('s4096\nn2\n')
        for name,source in [('finish','service-finish'),('log/run','log-run')]: (directory/name).symlink_to(self.lib/source)
        (directory/'run').write_text(f'#!/bin/sh\nprintf "attempt\\n" >> attempts\nprintf "100\\n" > started\nexit {exit_code}\n');(directory/'run').chmod(0o700)
        process=subprocess.Popen([str(self.prefix/'bin/busybox-net'),'runsv',str(directory)],env=self.env,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,start_new_session=True)
        # cleanup 终止本用例的监督器进程组，覆盖日志子进程。
        # 先请求正常退出并等待，超时才升级为强制回收。
        # 会话由本用例创建，不按系统中的通用名称匹配进程。
        # 已正常退出的进程允许忽略，避免清理掩盖实际测试结果。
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
        logged=(self.run/'logs/main/current').read_text()
        self.assertIn('Service held down after fatal exit or restart budget',logged)

    # test_main_waits_for_network_and_clock_before_loading_credentials 验证两个门禁。
    # 受控应用只写启动标记并检查样例密钥是否存在，不连接平台。
    # 单独提供网络就绪时仍不能执行，校时就绪后才能接替应用。
    # stdout 与 stderr 各写一条不同标记，覆盖曾丢失诊断的回归。
    # 最终两条标记都必须在 stdout 中，stderr 捕获应为空。
    # 返回内容也要检查样例密钥没有泄露到日志。
    def test_main_waits_for_network_and_clock_before_loading_credentials(self):
        app=self.root/'fixture-app'
        app.write_text('#!/bin/sh\nprintf started > "$FIXTURE_ROOT/app.started"\nprintf "stdout-marker\\n"\nprintf "stderr-marker\\n" >&2\n[ -n "$CUBEE_DEVICE_SECRET" ]\n')
        app.chmod(0o700)
        self.config+=f'\nCUBEE_APP={app}\n';self.write_config()
        self.mock('pidof','#!/bin/sh\nexit 1\n')
        process=subprocess.Popen([str(BB),'ash',str(self.lib/'main-run')],env=self.env,cwd=self.root,stdout=subprocess.PIPE,stderr=subprocess.PIPE,start_new_session=True)
        # cleanup 只清理当前用例派生的主控脚本进程组。
        # 未通过门禁时可能还在等待，需要主动终止并回收。
        # 脚本已结束则直接释放捕获管道，不另发进程信号。
        # 关闭 stdout/stderr 句柄，避免测试自身积累文件描述符。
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
        self.assertIn(b'stdout-marker',stdout)
        self.assertIn(b'stderr-marker',stdout)
        self.assertEqual(stderr,b'')

    # test_clock_bootstrap_uses_target_supported_timeout_flags 验证厂家命令兼容性。
    # 替身 timeout 只记录参数并失败，不能启动真实 NTP 调钟。
    # 等待首轮调用后核对 SIGKILL 和等待预算，拒绝不支持的选项。
    # 失败后没有就绪文件，主控不能因测试返回而被错误放行。
    # 最后清理重试循环所在的会话，避免后台 sleep 遗留。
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

    # test_log_rotation_is_bounded 向真实 svlogd 输入持续日志。
    # 使用无敏感信息的固定行跨越多次轮转边界。
    # 归档数量与总字节同时受检，避免只限制文件数却留下巨大 current。
    # 字节预算允许整行和缓冲区边界差，不把目标大小当精确截断值。
    # communicate 的期限防止管道未关闭时测试长期阻塞。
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
