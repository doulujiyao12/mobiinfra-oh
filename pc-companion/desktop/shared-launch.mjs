import path from 'node:path';
import { execFile, fork, spawn } from 'node:child_process';
import { promisify } from 'node:util';
import { readFile } from 'node:fs/promises';
import { setTimeout as delay } from 'node:timers/promises';
import { DesktopIpc } from '../../bridge/codex/desktop-ipc.mjs';
import { DaemonRpc } from '../../bridge/codex/daemon-rpc.mjs';
import { validatedDaemonSocket } from '../../bridge/codex/daemon-discovery.mjs';
import { clearSharedDesktopFiles, desktopLaunchArgs, listSharedDesktopFolders, sharedDesktopRecord, sharedDesktopState } from '../host/shared-desktop.mjs';

const exec = promisify(execFile);
// Resolve the registered GUI, then correlate its own local app-server child tree.
// Get-Process alone also sees CLI sessions, renderer processes and other desktops.
const inspectScript = String.raw`
$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)
$pkg = Get-AppxPackage -Name OpenAI.Codex | Sort-Object Version -Descending | Select-Object -First 1
if (!$pkg) { '{}' ; exit }
$apps = (Get-AppxPackageManifest $pkg).Package.Applications.Application
$entry = @($apps | Where-Object { [IO.Path]::GetFileName($_.Executable) -match '^(ChatGPT|Codex)\.exe$' })
if ($entry.Count -ne 1) { '{}' ; exit }
$exe = [IO.Path]::GetFullPath([IO.Path]::Combine($pkg.InstallLocation,$entry[0].Executable))
$cli = [IO.Path]::Combine([IO.Path]::GetDirectoryName($exe),'resources','codex.exe')
$session = [Diagnostics.Process]::GetCurrentProcess().SessionId
$all = @(Get-CimInstance Win32_Process -Filter "SessionId=$session" | Where-Object {
  $_.ExecutablePath -eq $exe -or $_.ExecutablePath -eq $cli
})
$roots = @($all | Where-Object { $_.ExecutablePath -eq $exe -and $_.CommandLine -and $_.CommandLine -notmatch '\s--type=' -and
  $_.ParentProcessId -notin @($all.ProcessId) })
$result = @{ executable=$exe; cli=$cli; count=$roots.Count; stdio=$false; visible=$false }
if ($roots.Count -eq 1) {
  $root=$roots[0]; $p=Get-Process -Id $root.ProcessId -ErrorAction Stop
  $owner=Invoke-CimMethod -InputObject $root -MethodName GetOwnerSid
  if ($owner.ReturnValue -ne 0 -or $owner.Sid -ne [Security.Principal.WindowsIdentity]::GetCurrent().User.Value) {
    $result.count=-1; $result | ConvertTo-Json -Compress; exit
  }
  $result.pid=$p.Id; $result.created=$p.StartTime.ToUniversalTime().Ticks.ToString()
  $result.visible=$p.MainWindowHandle -ne 0
  $result.custom=$root.CommandLine -match '\s--(user-data-dir|profile-directory|remote-debugging-port)(=|\s)'
  foreach($c in $all) {
    if ($c.ExecutablePath -ne $cli -or $c.CommandLine -notmatch '\sapp-server(\s|$)' -or
        $c.CommandLine -match 'app-server\s+(daemon|proxy)|--listen[= ]+(unix|ws|off)') {continue}
    $ancestor=$c.ParentProcessId
    for ($i=0;$i -lt 10 -and $ancestor;$i++) {
      if ($ancestor -eq $p.Id) {$result.stdio=$true;break}
      $parent=$all | Where-Object ProcessId -eq $ancestor | Select-Object -First 1
      $ancestor=$parent.ParentProcessId
    }
  }
}
$result | ConvertTo-Json -Compress
`;

const residualInspectScript = String.raw`
$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)
$sid = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
$session = [Diagnostics.Process]::GetCurrentProcess().SessionId
$shareRoot = [IO.Path]::GetFullPath($env:CM_SHARE_ROOT).TrimEnd('\')
$shareSlash = $shareRoot.Replace('\', '/')
$workerPid = [int]$env:CM_WORKER_PID
$backendPid = [int]$env:CM_BACKEND_PID
$workerExe = $env:CM_WORKER_EXE
$backendExe = $env:CM_BACKEND_EXE
$matched = @()
foreach ($proc in @(Get-CimInstance Win32_Process -Filter "SessionId=$session")) {
  if (!$proc.CommandLine -or !$proc.ExecutablePath) { continue }
  $cmd = $proc.CommandLine
  $exe = $proc.ExecutablePath
  $name = [IO.Path]::GetFileName($exe)
  $isWorker = $cmd -match '(?:^|\s)desktop-share-worker(?:\s|$)' -and
    (($workerExe -and $exe -ieq $workerExe) -or $name -ieq 'node.exe') -and
    (($workerPid -gt 0 -and $proc.ProcessId -eq $workerPid) -or ($backendExe -and $cmd.IndexOf($backendExe, [StringComparison]::OrdinalIgnoreCase) -ge 0))
  $isBackend = $cmd -match '\bapp-server\b' -and $cmd -match '--listen[= ]+unix://' -and
    ($cmd.IndexOf($shareRoot, [StringComparison]::OrdinalIgnoreCase) -ge 0 -or $cmd.IndexOf($shareSlash, [StringComparison]::OrdinalIgnoreCase) -ge 0) -and
    (($backendExe -and $exe -ieq $backendExe) -or $name -ieq 'codex.exe' -or ($backendPid -gt 0 -and $proc.ProcessId -eq $backendPid))
  if (!$isWorker -and !$isBackend) { continue }
  $owner = Invoke-CimMethod -InputObject $proc -MethodName GetOwnerSid
  if ($owner.ReturnValue -ne 0 -or $owner.Sid -ne $sid) { continue }
  $matched += @{ pid = [int]$proc.ProcessId; role = $(if ($isWorker) { 'worker' } else { 'backend' }); executable = $exe }
}
@{ pids = @($matched | ForEach-Object { $_.pid }); items = $matched } | ConvertTo-Json -Compress
`;

const terminateResidualScript = String.raw`
$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)
$sid = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
$session = [Diagnostics.Process]::GetCurrentProcess().SessionId
$shareRoot = [IO.Path]::GetFullPath($env:CM_SHARE_ROOT).TrimEnd('\')
$shareSlash = $shareRoot.Replace('\', '/')
$workerExe = $env:CM_WORKER_EXE
$backendExe = $env:CM_BACKEND_EXE
$targets = @($env:CM_TARGET_PIDS -split ',' | Where-Object { $_ -match '^\d+$' } | ForEach-Object { [int]$_ })
$stopped = @()
foreach ($proc in @(Get-CimInstance Win32_Process -Filter "SessionId=$session")) {
  if ($targets -notcontains [int]$proc.ProcessId) { continue }
  if (!$proc.CommandLine -or !$proc.ExecutablePath) { continue }
  $cmd = $proc.CommandLine
  $exe = $proc.ExecutablePath
  $name = [IO.Path]::GetFileName($exe)
  $isWorker = $cmd -match '(?:^|\s)desktop-share-worker(?:\s|$)' -and (($workerExe -and $exe -ieq $workerExe) -or $name -ieq 'node.exe')
  $isBackend = $cmd -match '\bapp-server\b' -and $cmd -match '--listen[= ]+unix://' -and
    ($cmd.IndexOf($shareRoot, [StringComparison]::OrdinalIgnoreCase) -ge 0 -or $cmd.IndexOf($shareSlash, [StringComparison]::OrdinalIgnoreCase) -ge 0) -and
    (($backendExe -and $exe -ieq $backendExe) -or $name -ieq 'codex.exe')
  if (!$isWorker -and !$isBackend) { continue }
  $owner = Invoke-CimMethod -InputObject $proc -MethodName GetOwnerSid
  if ($owner.ReturnValue -ne 0 -or $owner.Sid -ne $sid) { continue }
  Stop-Process -Id $proc.ProcessId -Force -ErrorAction SilentlyContinue
  $stopped += [int]$proc.ProcessId
}
@{ stopped = $stopped } | ConvertTo-Json -Compress
`;

async function powershell(script, extra = {}, timeout = 12000) {
  const system = path.join(process.env.SystemRoot, 'System32', 'WindowsPowerShell', 'v1.0');
  const env = { ...process.env, ...extra, PSModulePath: path.join(system, 'Modules') };
  const { stdout } = await exec(path.join(system, 'powershell.exe'), ['-NoProfile','-NonInteractive','-EncodedCommand',
    Buffer.from(script,'utf16le').toString('base64')], { env, windowsHide: true, timeout });
  return stdout.trim();
}
export const inspectWindowsDesktop = async () => JSON.parse(await powershell(inspectScript));

export async function inspectWindowsResidual(directory, record = sharedDesktopRecord(directory), info = null, force = false) {
  const folders = listSharedDesktopFolders(directory);
  const hasFiles = Boolean(record || folders.length);
  if (!hasFiles && !force) return { pids: [], hasFiles: false };
  try {
    const raw = JSON.parse(await powershell(residualInspectScript, {
      CM_SHARE_ROOT: path.resolve(directory, 'share'),
      CM_WORKER_PID: String(record?.workerPid || 0),
      CM_BACKEND_PID: String(record?.backendPid || 0),
      CM_WORKER_EXE: record?.workerExec || '',
      CM_BACKEND_EXE: record?.cli || info?.cli || ''
    }));
    const pids = Array.isArray(raw.pids) ? raw.pids.filter(pid => Number.isSafeInteger(pid) && pid > 0) : [];
    return { pids, hasFiles };
  } catch {
    return { pids: [], hasFiles };
  }
}

export async function terminateWindowsResidual(directory, pids, record = sharedDesktopRecord(directory), info = null) {
  const unique = [...new Set((pids || []).filter(pid => Number.isSafeInteger(pid) && pid > 0))];
  if (!unique.length) return { stopped: [] };
  return JSON.parse(await powershell(terminateResidualScript, {
    CM_SHARE_ROOT: path.resolve(directory, 'share'),
    CM_TARGET_PIDS: unique.join(','),
    CM_WORKER_EXE: record?.workerExec || '',
    CM_BACKEND_EXE: record?.cli || info?.cli || ''
  }));
}

export function classifyDesktop(info, active, legacy, residual = null) {
  if (info.count === 1 && info.pid && info.pid === active?.pid) {
    return { state:'shared', text:'桌面已接入共享后台。请在手机打开同一项目的原会话。', canStop: true, stopKind: 'active' };
  }
  if (residual?.pids?.length) {
    return {
      state: 'stale',
      text: '检测到残留的 ClawMate 共享后台进程（PID ' + residual.pids.join(', ') + '）。点击「清理残留共享」可安全结束并清理。',
      canStop: true,
      stopKind: 'stale'
    };
  }
  if (residual?.hasFiles) {
    return {
      state: 'stale',
      text: '检测到残留的共享状态文件或控制 socket。点击「清理残留共享」清除后即可重新启用。',
      canStop: true,
      stopKind: 'stale'
    };
  }
  if (!info.executable) return { state:'unsupported', text:'未找到可自动重启的 Windows 版 Codex 桌面。' };
  if (info.count === 0) return { state:'off', text:'桌面未运行。可以直接以共享方式打开。' };
  if (info.count !== 1 || info.custom) return { state:'unknown', text:'检测到多个实例或自定义启动参数，请保留当前启动方式。' };
  if (legacy) return { state:'available', text:'检测到桌面共享通道。请在手机打开原会话。' };
  if (info.stdio && info.visible) return { state:'private', text:'当前桌面使用独立连接，手机无法实时接入这里打开的会话。' };
  return { state:'unknown', text:'暂时无法确认桌面连接方式。请打开 Codex 主窗口后重新检查。' };
}

export async function probeSharing(directory) {
  if (process.platform !== 'win32') return { state:'notApplicable', text:'自动重启适用于 Windows 桌面。' };
  const info = await inspectWindowsDesktop();
  const record = sharedDesktopRecord(directory);
  let active = sharedDesktopState(directory);
  if (active?.pid === info.pid && active) {
    const socket = await validatedDaemonSocket(active.socket);
    if (socket) {
      const check = new DaemonRpc(socket, { proxy:{ command:info.cli, environment:process.env } });
      try { await check.initialize(); } catch { active = null; } finally { check.close(); }
    } else active = null;
  }
  let legacy = false;
  if (info.pid && info.stdio) {
    const ipc = new DesktopIpc();
    try { await ipc.connect(); legacy = true; } catch {} finally { ipc.close(); }
  }
  const isActiveShared = info.count === 1 && info.pid && info.pid === active?.pid;
  const residual = isActiveShared ? null : await inspectWindowsResidual(directory, record, info);
  return { ...classifyDesktop(info, active, legacy, residual), info, record, residual };
}

async function closeWindow(info, mode = 'switch') {
  const script = await readFile(new URL('./quit-codex.ps1', import.meta.url), 'utf8');
  let result;
  try {
    result = await powershell(script, {CM_DESKTOP_PID:String(info.pid), CM_DESKTOP_CREATED:info.created,
      CM_DESKTOP_EXE:info.executable}, 60000);
  } catch { result = 'unavailable'; }
  if (result !== 'closed') {
    throw new Error(mode === 'stop' ?
      'Codex 尚未正常退出。请保存工作，通过桌面菜单手动关闭 Codex 后重试。' :
      'Codex 尚未正常退出。请保存工作，通过桌面菜单退出后，再点击「以共享方式打开」。');
  }
}

export async function stopWindowsSharing({
  directory,
  consent,
  probe = probeSharing,
  close = info => closeWindow(info, 'stop'),
  inspect = inspectWindowsDesktop,
  inspectResidual = inspectWindowsResidual,
  terminateResidual = terminateWindowsResidual,
  cleanupFiles = clearSharedDesktopFiles,
  wait = delay,
  now = Date.now
}) {
  const before = await probe(directory);
  if (!before.canStop) return { ...before, message: before.text, canceled: true };
  if (!await consent(before)) return { ...before, message: before.text, canceled: true };

  if (before.stopKind === 'active') {
    const current = await inspect();
    if (current.count === 1 && current.pid === before.info?.pid) {
      await close(current);
    } else if (current.count !== 0) {
      throw new Error('确认期间 Codex 实例发生变化，请重新检查共享状态。');
    }
    const deadline = now() + 5000;
    let remaining = await inspectResidual(directory, before.record, before.info, true);
    while (remaining.pids.length && now() < deadline) {
      await wait(250);
      remaining = await inspectResidual(directory, before.record, before.info, true);
    }
    if (remaining.pids.length) {
      await terminateResidual(directory, remaining.pids, before.record, before.info);
      const killDeadline = now() + 3000;
      do {
        await wait(200);
        remaining = await inspectResidual(directory, before.record, before.info, true);
      } while (remaining.pids.length && now() < killDeadline);
      if (remaining.pids.length) {
        throw new Error('残留的 ClawMate 共享进程未能退出（PID ' + remaining.pids.join(', ') + '），请手动结束后重试。');
      }
    }
    cleanupFiles(directory);
  } else {
    let remaining = await inspectResidual(directory, before.record, before.info, true);
    if (remaining.pids.length) {
      await terminateResidual(directory, remaining.pids, before.record, before.info);
      const killDeadline = now() + 3000;
      do {
        await wait(200);
        remaining = await inspectResidual(directory, before.record, before.info, true);
      } while (remaining.pids.length && now() < killDeadline);
      if (remaining.pids.length) {
        throw new Error('残留的 ClawMate 共享进程未能退出（PID ' + remaining.pids.join(', ') + '），请手动结束后重试。');
      }
    }
    cleanupFiles(directory);
  }

  const after = await probe(directory);
  return {
    ...after,
    message: before.stopKind === 'active' ? '已结束 Codex 共享并关闭 Codex 桌面。' : '已清理残留的共享进程与文件。'
  };
}

function next(worker, kind, timeout) {
  return new Promise((resolve, reject) => {
    const cleanup = () => { clearTimeout(timer); worker.off('message', message); worker.off('exit', ended); worker.off('error', ended); };
    const ended = () => { cleanup(); reject(new Error('共享启动进程提前退出。')); };
    const message = value => {
      if (value.kind === kind || value.kind === 'error') {
        cleanup(); if (value.kind === 'error') reject(new Error(value.message)); else resolve();
      }
    };
    const timer = setTimeout(() => { cleanup(); reject(new Error('尚未确认桌面接入共享后台。请查看桌面窗口后重新检查；如需恢复，可正常退出并从原快捷方式打开。')); }, timeout);
    worker.on('message', message); worker.once('exit', ended); worker.once('error', ended);
  });
}

export async function supportsSharedUrl(filename, openStream) {
  const needle = Buffer.from('CODEX_APP_SERVER_WS_URL');
  let tail = Buffer.alloc(0);
  for await (const chunk of openStream(filename)) {
    const data = Buffer.concat([tail,chunk]);
    if (data.includes(needle)) return true;
    tail = data.subarray(Math.max(0,data.length - needle.length + 1));
  }
  return false;
}

export async function switchDesktop({ directory, layout, consent, idle, openStream, probe = probeSharing,
  close = closeWindow, inspect = inspectWindowsDesktop, startWorker = fork, restore = spawn }) {
  const before = await probe(directory);
  if (!['private','off'].includes(before.state)) return before.text;
  const info = before.info;
  if (!await supportsSharedUrl(path.join(path.dirname(info.executable),'resources','app.asar'), openStream)) {
    throw new Error('此桌面版本未找到共享启动入口，请更新桌面后重试。');
  }
  if (!await consent(before.state)) return '已取消。';
  await idle();
  const worker = startWorker(layout.cli, ['desktop-share-worker',info.cli], { execPath:layout.node, execArgv:[],
    env:{...process.env,CLAWMATE_CODEX_DATA_DIR:directory}, detached:true, windowsHide:true, stdio:['ignore','ignore','ignore','ipc'] });
  let wasClosed = false;
  try {
    await next(worker,'ready',18000);
    const current = await probe(directory);
    if (current.state !== before.state || current.info?.executable !== info.executable ||
      current.info?.pid !== info.pid || current.info?.created !== info.created) throw new Error('桌面状态已变化，请重新检查。');
    await idle();
    if (before.state === 'private') { await close(info); wasClosed = true; }
    const remaining = await inspect();
    if (remaining.count !== 0 || remaining.executable !== info.executable) throw new Error('桌面实例或安装位置已变化，请重新检查。');
    const started = next(worker,'launched',10000);
    worker.send({ executable:info.executable }); await started;
    await next(worker,'connected',45000);
    return '桌面已接入共享后台。在电脑打开原会话后，即可从手机继续。';
  } catch (error) {
    if (wasClosed) {
      const current = await inspect();
      if (current.count === 0 && current.executable === info.executable) {
        const child = restore(info.executable, desktopLaunchArgs(), { detached:true, stdio:'ignore' });
        await new Promise((resolve,reject) => { child.once('spawn',resolve); child.once('error',reject); });
        child.unref();
        throw new Error(error.message + ' 已按原方式重新打开 Codex。');
      }
    }
    throw error;
  } finally {
    if (worker.connected) worker.disconnect();
    worker.unref();
  }
}
