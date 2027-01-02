import { deviceInfo } from '@kit.BasicServicesKit';
import { fileIo as fs } from '@kit.CoreFileKit';
import { JSON as ArkJSON } from '@kit.ArkTS';
import { PC_NPU_FORMAT, PC_NPU_W4A16_FORMAT } from '../config/ModelDownloadConfig';

export function isPcNpuDevice(): boolean {
  return deviceInfo.deviceType === '2in1' || deviceInfo.deviceType === 'pc';
}

export function isPcNpuConfig(path: string): boolean {
  try {
    let config = ArkJSON.parse(fs.readTextSync(path)) as Record<string, Object>;
    return config['format'] === PC_NPU_FORMAT || config['format'] === PC_NPU_W4A16_FORMAT;
  } catch (e) {
    return false;
  }
}

// The load status can include a second line with the local model directory.
export function pcNpuLoadError(status: string): string {
  let detail = status.split('\n')[0].replace(/^自动加载模型失败: /, '').replace(/^error: PC-NPU: /, '')
    .replace(/path=\S+/g, 'path=<hidden>').replace(/device_id=\S+/g, 'device_id=<hidden>').trim();
  return 'PC-NPU 模型加载失败。' + detail.substring(0, 300) + '\n可在本地模型设置中复制 PC-NPU 诊断日志。';
}

function controlSummary(lines: string[]): string {
  for (let i = lines.length - 1; i >= 0; i--) {
    let line = lines[i];
    if (!line.startsWith('[PC-NPU] diagnosis=')) { continue; }
    if (line.includes(' activation=w4a16') && line.includes(' w4a16=run_ok')) {
      return 'W4A16 单算子通过，完整模型的首组投影图创建执行器失败。请保留各图的加载记录和系统 HiAI 日志。';
    }
    if (line.includes(' w4a8=construct_null') && line.includes(' w4a16=run_ok')) {
      return '同尺寸 W4A16 单算子通过，W4A8 单算子创建执行器失败。';
    }
    if (line.includes(' w4a8=run_ok') && line.includes(' mixed=construct_null')) {
      return 'W4A8 单算子通过，加入类型转换和切片后创建执行器失败。';
    }
    if (line.includes(' w4a8=run_ok') && line.includes(' mixed=run_ok')) {
      return '小型 W4A8 单算子和混合图均通过，目标模型仍失败。请对照各图的形状和加载记录。';
    }
    if (line.includes(' w4a8=construct_null') && line.includes(' w4a16=construct_null')) {
      return '两种独立投影均无法创建执行器，请结合系统 HiAI 日志排查。';
    }
    break;
  }
  return '';
}

// Exclude unrelated logs (including chat text), paths and device identifiers.
export function pcNpuDiagnostics(nativeLogs: string): string {
  let lines: string[] = [];
  for (let line of nativeLogs.split('\n')) {
    if (!line.startsWith('[PC-NPU] ')) { continue; }
    if (line.startsWith('[PC-NPU] load runtime=')) { lines = []; }
    lines.push(line.replace(/path=\S+/g, 'path=<omc>').replace(/device_id=\d+/g, 'device_id=<hidden>'));
  }
  if (lines.length === 0) { return ''; }
  let system = 'OS=' + deviceInfo.osFullName + ' API=' + String(deviceInfo.sdkApiVersion) +
    ' type=' + deviceInfo.deviceType;
  // Preserve the cold load, HiAI version and the first projection attempt even if
  // subsequent graph loads and retries fill the diagnostic window.
  if (lines.length > 320) {
    lines = lines.slice(0, 40).concat(lines.slice(-280));
  }
  let summary = controlSummary(lines);
  return system + '\n' + (summary.length > 0 ? summary + '\n' : '') + lines.join('\n');
}
