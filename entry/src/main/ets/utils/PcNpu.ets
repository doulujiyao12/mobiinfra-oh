import { deviceInfo } from '@kit.BasicServicesKit';
import { fileIo as fs } from '@kit.CoreFileKit';
import { JSON as ArkJSON } from '@kit.ArkTS';
import { PC_NPU_FORMAT } from '../config/ModelDownloadConfig';

export function isPcNpuDevice(): boolean {
  return deviceInfo.deviceType === '2in1' || deviceInfo.deviceType === 'pc';
}

export function isPcNpuConfig(path: string): boolean {
  try {
    let config = ArkJSON.parse(fs.readTextSync(path)) as Record<string, Object>;
    return config['format'] === PC_NPU_FORMAT;
  } catch (e) {
    return false;
  }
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
  // Preserve the cold load, HiAI version and the first W4A8 attempt even if
  // subsequent graph loads and retries fill the diagnostic window.
  if (lines.length > 320) {
    lines = lines.slice(0, 40).concat(lines.slice(-280));
  }
  return system + '\n' + lines.join('\n');
}
