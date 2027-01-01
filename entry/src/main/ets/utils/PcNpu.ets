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
