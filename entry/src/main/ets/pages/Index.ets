import entry from 'libentry.so';
import { router } from '@kit.ArkUI';


import { http } from '@kit.NetworkKit';
import { BusinessError } from '@kit.BasicServicesKit';
import { common } from '@kit.AbilityKit';
import { util } from '@kit.ArkTS';
import fs from '@ohos.file.fs';
import mnnllm from 'libentry.so';
import { LlmServer } from '../utils/LlmServer';
import { promptAction } from '@kit.ArkUI';
import { photoAccessHelper } from '@kit.MediaLibraryKit';

interface ServerFile {
  name: string;
  size: number;
}

PersistentStorage.persistProp('wirelessIp', '101.5.155.98:35729');
PersistentStorage.persistProp('serverIp', 'http://166.111.53.96:9123');
PersistentStorage.persistProp('hdcServerIp', 'http://166.111.53.96:9124');

@Entry
@Component
struct Index {
  @State output: string = '请先检查服务器连接';
  @State chatHistory: string = '';
  @State userInput: string = '';
  @State downloading: boolean = false;
  @State modelLoaded: boolean = false;
  @State connected: boolean = false;
  @State autoConfirm: boolean = false;
  @State debugImagePath: string = '';
  @State pickedImagePath: string = '';
  @State selectedModelVariant: string = '';
  // Visual NPU chunk OM source: true = prefer the online-compilation cache,
  // false = prefer the pre-compiled offline OMG artefacts.
  @State preferOnlineOm: boolean = true;
  // Release each chunk's host-side OM copy after it is loaded onto the NPU
  // (default on; the model stays resident on the NPU either way).
  @State releaseOmBuffer: boolean = true;
  // Device memory overcommitment plan for the NNRt builds: 'high' (default,
  // least device memory) | 'low' | 'unset'.
  @State omMemoryReusePlan: string = 'high';
  // Prefer the engine's HiAI path for the visual NPU chunks, with the chunks
  // built/loaded during loadModel() (so the first image turn is not slowed by
  // the HiAI compile/load).
  @State hiaiPrewarm: boolean = true;
  @State customOppReady: boolean = false;
  @State threadNumInput: string = '4';
  @State backendTypeInput: string = 'cpu';
  @State mllmBackendTypeInput: string = 'cpu';
  @StorageLink('serverIp') serverIp: string = 'http://166.111.53.96:9123';
  @StorageLink('hdcServerIp') hdcServerIp: string = 'http://166.111.53.96:9124';
  @StorageLink('wirelessIp') wirelessIp: string = '101.5.155.98:35729';
  @State isThinking: boolean = false;
  @State buttonScale: number = 1.0;

  private filesDir: string = '';
  private modelDir: string = '';
  private serverFiles: ServerFile[] = [];
  private totalBytesAll: number = 0;
  
  // 我们将 PC 控制的服务端作为单例保存
  private llmServer: LlmServer = new LlmServer();

  aboutToAppear() {
    let ctx = getContext(this) as common.UIAbilityContext;
    this.filesDir = ctx.filesDir;
    this.syncModelDir();
    try {
      mnnllm.initLogFile(this.filesDir + '/mnn_runtime.log');
    } catch (e) {
      console.error('initLogFile failed: ' + JSON.stringify(e));
    }
    // Push the default OM source preference (online cache) to the native side so
    // it matches the checkbox state before the first loadModel() call.
    try {
      mnnllm.setOmSource(this.preferOnlineOm ? 'online' : 'offline');
    } catch (e) {
      console.error('setOmSource failed: ' + JSON.stringify(e));
    }
    // Default: release each chunk's host buffer after loading it onto the NPU.
    try {
      mnnllm.setOmReleaseBuffer(this.releaseOmBuffer);
    } catch (e) {
      console.error('setOmReleaseBuffer failed: ' + JSON.stringify(e));
    }
    // Default: HIGH device-memory overcommit so all chunks can stay resident.
    try {
      mnnllm.setOmMemoryReusePlan(this.omMemoryReusePlan as 'high' | 'low' | 'unset');
    } catch (e) {
      console.error('setOmMemoryReusePlan failed: ' + JSON.stringify(e));
    }
    // Default: HiAI path with eager warm-up at load time.
    try {
      mnnllm.setHiaiPrewarm(this.hiaiPrewarm, 608);
    } catch (e) {
      console.error('setHiaiPrewarm failed: ' + JSON.stringify(e));
    }
    this.prepareCustomOpp();
  }

  private prepareCustomOpp(): boolean {
    let ctx = getContext(this) as common.UIAbilityContext;
    try {
      let res = mnnllm.prepareCustomOpp(ctx.resourceManager, this.filesDir + '/custom_opp');
      this.customOppReady = (res === 'ok');
      if (!this.customOppReady) {
        this.output = '自定义算子准备失败: ' + res;
      }
      return this.customOppReady;
    } catch (e) {
      this.customOppReady = false;
      this.output = '自定义算子准备异常: ' + JSON.stringify(e);
      return false;
    }
  }

  private getCurrentModelFolderName(): string {
    return this.selectedModelVariant.length > 0 ? this.selectedModelVariant : 'model';
  }

  private syncModelDir(): void {
    this.modelDir = `${this.filesDir}/${this.getCurrentModelFolderName()}`;
  }

  private switchModelVariant(variant: string): void {
    let nextVariant = '';
    if (variant === 'modelv2' || variant === 'modelv3' || variant === 'modelv4' || variant === 'model_omc' || variant === 'model_cann_llm' || variant === 'model_cann_full') {
      nextVariant = variant;
    }
    if (this.selectedModelVariant === nextVariant) {
      return;
    }
    this.selectedModelVariant = nextVariant;
    this.syncModelDir();
    this.modelLoaded = false;
    this.output = `模型路径已切换至: ${this.getCurrentModelFolderName()}`;
  }

  formatSize(bytes: number): string {
    if (bytes < 1024) return `${bytes}B`;
    if (bytes < 1048576) return `${(bytes / 1024).toFixed(1)}KB`;
    if (bytes < 1073741824) return `${(bytes / 1048576).toFixed(1)}MB`;
    return `${(bytes / 1073741824).toFixed(2)}GB`;
  }

  clearScreenshots() {
    try {
      let files = fs.listFileSync(this.filesDir);
      let count = 0;
      for (let f of files) {
        if (f.startsWith('agent_') || f.toLowerCase().endsWith('.jpg') || f.toLowerCase().endsWith('.jpeg')) {
          try { fs.unlinkSync(`${this.filesDir}/${f}`); } catch(e) {}
          count++;
        }
      }
      this.output = `清理成功！删除了 ${count} 张缓存截图。`;
      this.debugImagePath = '';
    } catch(e) {
      this.output = `清理截图失败: ${e}`;
    }
  }

  listScreenshots() {
    try {
      let files = fs.listFileSync(this.filesDir);
      let screenshots = files.filter(f => f.toLowerCase().endsWith('.jpg') || f.toLowerCase().endsWith('.jpeg') || f.startsWith('agent_'));
      if (screenshots.length > 0) {
        this.output = `====== 沙箱内截图文件列表 ======\n${screenshots.join('\n')}`;
      } else {
        this.output = `沙箱内当前没有截图文件。`;
      }
    } catch (e) {
      this.output = `列出截图失败: ${e}`;
    }
  }

  // 从系统相册（含截屏录屏相册）挑选一张图片，复制到当前模型目录下并保存路径
  async pickImageFromAlbum() {
    try {
      // 1. 调起系统图库选择器，仅图片、单选（截图/录屏分类天然可选）
      const pickerOptions: photoAccessHelper.PhotoSelectOptions = new photoAccessHelper.PhotoSelectOptions();
      pickerOptions.MIMEType = photoAccessHelper.PhotoViewMIMETypes.IMAGE_TYPE;
      pickerOptions.maxSelectNumber = 1;
      const picker: photoAccessHelper.PhotoViewPicker = new photoAccessHelper.PhotoViewPicker();
      const result: photoAccessHelper.PhotoSelectResult = await picker.select(pickerOptions);

      if (!result.photoUris || result.photoUris.length === 0) {
        this.output = '未选择图片';
        return;
      }
      const srcUri: string = result.photoUris[0];

      // 2. 目标路径：当前模型目录 / user_pick.jpg（固定文件名，每次覆盖）
      try { fs.mkdirSync(this.modelDir); } catch (e) {}
      const dstPath: string = `${this.modelDir}/user_pick.jpg`;

      // 3. 通过 fd 流式拷贝（picker 返回的 uri 由系统临时授权，可直接 open）
      const srcFile: fs.File = fs.openSync(srcUri, fs.OpenMode.READ_ONLY);
      try {
        if (!fs.accessSync(this.modelDir)) fs.mkdirSync(this.modelDir);
        const dstFile: fs.File = fs.openSync(dstPath, fs.OpenMode.CREATE | fs.OpenMode.WRITE_ONLY | fs.OpenMode.TRUNC);
        try {
          const buf: ArrayBuffer = new ArrayBuffer(256 * 1024);
          let readLen: number = fs.readSync(srcFile.fd, buf);
          while (readLen > 0) {
            fs.writeSync(dstFile.fd, buf);
            readLen = fs.readSync(srcFile.fd, buf);
          }
        } finally {
          try { fs.closeSync(dstFile); } catch (e) {}
        }
      } finally {
        try { fs.closeSync(srcFile); } catch (e) {}
      }

      this.pickedImagePath = dstPath;
      this.debugImagePath = 'file://' + dstPath;   // 复用已有的预览块
      this.output = `已从相册选取并保存图片到:\n${dstPath}\n下次发送将附加 <img> 标签`;
    } catch (e) {
      this.output = `选取图片失败: ${e}`;
    }
  }

  private removePathRecursive(targetPath: string): number {
    let deleted = 0;
    let st: fs.Stat;
    try {
      st = fs.statSync(targetPath);
    } catch (e) {
      return 0;
    }
    if (st.isDirectory()) {
      let children: string[] = [];
      try {
        children = fs.listFileSync(targetPath);
      } catch (e) {
        children = [];
      }
      for (let child of children) {
        deleted += this.removePathRecursive(`${targetPath}/${child}`);
      }
      try {
        fs.rmdirSync(targetPath);
      } catch (e) {}
    } else {
      try {
        fs.unlinkSync(targetPath);
        deleted++;
      } catch (e) {}
    }
    return deleted;
  }

  private ensureParentDirs(filePath: string): void {
    let lastSlash = filePath.lastIndexOf('/');
    if (lastSlash <= 0) {
      return;
    }
    let dirPath = filePath.substring(0, lastSlash);
    let parts = dirPath.split('/');
    let cur = '';
    for (let part of parts) {
      if (part.length === 0) {
        continue;
      }
      cur = `${cur}/${part}`;
      try {
        if (!fs.accessSync(cur)) {
          fs.mkdirSync(cur);
        }
      } catch (e) {
        try { fs.mkdirSync(cur); } catch (e2) {}
      }
    }
  }

  deleteModelFiles() {
    try {
      if (!fs.accessSync(this.modelDir)) {
        this.output = `模型文件夹不存在，无需删除。`;
        return;
      }
      let entries = fs.listFileSync(this.modelDir);
      let count = 0;
      for (let f of entries) {
        count += this.removePathRecursive(`${this.modelDir}/${f}`);
      }
      this.modelLoaded = false;
      this.output = `成功删除了 ${count} 个模型文件（含子目录），\n现在可以重新下载了。`;
    } catch (e) {
      this.output = `删除模型文件失败: ${e}`;
    }
  }

  deleteModelConfigJson() {
    let cfgPath = this.modelDir + '/config.json';
    try {
      if (!fs.accessSync(this.modelDir)) {
        this.output = `模型文件夹不存在: ${this.modelDir}`;
        return;
      }
      if (!fs.accessSync(cfgPath)) {
        this.output = `文件不存在: ${cfgPath}\n无需删除。`;
        return;
      }
      fs.unlinkSync(cfgPath);
      this.modelLoaded = false;
      this.output = `已删除 ${this.getCurrentModelFolderName()}/config.json。\n其他模型文件保留，可重新下载仅补 config.json。`;
    } catch (e) {
      this.output = `删除 config.json 失败: ${e}`;
    }
  }

  private calcPathSize(path: string): number {
    try {
      let children = fs.listFileSync(path);
      let sum = 0;
      for (let name of children) {
        let childPath = `${path}/${name}`;
        sum += this.calcPathSize(childPath);
      }
      return sum;
    } catch (e) {
      try {
        return fs.statSync(path).size;
      } catch (ee) {
        return 0;
      }
    }
  }

  private buildFileTree(path: string, depth: number, out: string[]): void {
    let indent = '';
    for (let i = 0; i < depth; i++) {
      indent += '  ';
    }
    try {
      let children = fs.listFileSync(path);
      let dirSize = this.calcPathSize(path);
      let baseName = path.substring(path.lastIndexOf('/') + 1);
      out.push(`${indent}[D] ${baseName}/ (${this.formatSize(dirSize)})`);
      children.sort();
      for (let name of children) {
        this.buildFileTree(`${path}/${name}`, depth + 1, out);
      }
    } catch (e) {
      let fileSize = 0;
      try { fileSize = fs.statSync(path).size; } catch (ee) {}
      let baseName = path.substring(path.lastIndexOf('/') + 1);
      out.push(`${indent}[F] ${baseName} (${this.formatSize(fileSize)})`);
    }
  }

  listModelFilesTree() {
    try {
      if (!fs.accessSync(this.modelDir)) {
        this.output = `模型目录不存在: ${this.modelDir}`;
        return;
      }
      let lines: string[] = [];
      this.buildFileTree(this.modelDir, 0, lines);
      this.output = `====== ${this.getCurrentModelFolderName()} 文件树 ======\n` +
        `根目录: ${this.modelDir}\n` +
        lines.join('\n');
    } catch (e) {
      this.output = `查看模型文件树失败: ${e}`;
    }
  }

  private deleteChunkVisionOmUnder(path: string): number {
    let deleted = 0;
    let children: string[] = [];
    try {
      children = fs.listFileSync(path);
    } catch (e) {
      return 0;
    }
    for (let name of children) {
      let childPath = `${path}/${name}`;
      if (name.startsWith('chunk_')) {
        let visionPath = `${childPath}/vision.om`;
        try {
          if (fs.accessSync(visionPath)) {
            fs.unlinkSync(visionPath);
            deleted++;
          }
        } catch (e) {}
      }
      deleted += this.deleteChunkVisionOmUnder(childPath);
    }
    return deleted;
  }

  deleteChunkVisionOmFiles() {
    try {
      if (!fs.accessSync(this.modelDir)) {
        this.output = `模型目录不存在: ${this.modelDir}`;
        return;
      }
      let count = this.deleteChunkVisionOmUnder(this.modelDir);
      this.output = `已在 ${this.getCurrentModelFolderName()} 下删除 ${count} 个 chunk_*/vision.om`;
    } catch (e) {
      this.output = `删除 chunk_*/vision.om 失败: ${e}`;
    }
  }

  deleteDebugOutputs() {
    let variants = ['model', 'modelv2', 'modelv3', 'modelv4', 'model_omc', 'model_cann_llm', 'model_cann_full'];
    let totalDeleted = 0;
    let results: string[] = [];
    for (let variant of variants) {
      let debugDir = `${this.filesDir}/${variant}/debug_outputs`;
      try {
        if (!fs.accessSync(debugDir)) {
          continue;
        }
        let files = fs.listFileSync(debugDir);
        let count = 0;
        for (let f of files) {
          try {
            fs.unlinkSync(`${debugDir}/${f}`);
            count++;
          } catch (e) {}
        }
        try {
          fs.rmdirSync(debugDir);
        } catch (e) {}
        totalDeleted += count;
        results.push(`${variant}/debug_outputs: ${count} files`);
      } catch (e) {
        // directory doesn't exist, skip
      }
    }
    if (totalDeleted === 0) {
      this.output = '所有 model 目录下均无 debug_outputs';
    } else {
      this.output = `已删除 ${totalDeleted} 个调试输出文件:\n${results.join('\n')}`;
    }
  }

  showConfigJson() {
    let cfgPath = this.modelDir + '/config.json';
    try {
      if (!fs.accessSync(cfgPath)) {
        this.output = `文件不存在: ${cfgPath}\n请先下载模型`;
        return;
      }
      let file = fs.openSync(cfgPath, fs.OpenMode.READ_ONLY);
      let stat = fs.statSync(cfgPath);
      let buf = new ArrayBuffer(stat.size);
      fs.readSync(file.fd, buf);
      fs.closeSync(file);
      let textDecoder = util.TextDecoder.create('utf-8');
      let content = textDecoder.decodeWithStream(new Uint8Array(buf));
      this.output = `====== ${this.getCurrentModelFolderName()}/config.json ======\n${content}`;
    } catch (e) {
      this.output = `读取 config.json 失败: ${e}`;
    }
  }

  updateConfigThreadNum() {
    let num = parseInt(this.threadNumInput);
    if (isNaN(num) || num <= 0) {
      this.output = '请输入有效的线程数 (正整数)';
      return;
    }
    
    let cfgPath = this.modelDir + '/config.json';
    try {
      if (!fs.accessSync(cfgPath)) {
        this.output = `文件不存在: ${cfgPath}`;
        return;
      }
      
      // 读取文件
      let fileRead = fs.openSync(cfgPath, fs.OpenMode.READ_ONLY);
      let stat = fs.statSync(cfgPath);
      let buf = new ArrayBuffer(stat.size);
      fs.readSync(fileRead.fd, buf);
      fs.closeSync(fileRead);
      
      let textDecoder = util.TextDecoder.create('utf-8');
      let content = textDecoder.decodeWithStream(new Uint8Array(buf));
      
      // 修改 JSON (ArkTS 强制类型严谨)
      let configObj = JSON.parse(content) as Record<string, Object>;
      configObj['thread_num'] = num;
      if (configObj['mllm']) {
        let mllmObj = configObj['mllm'] as Record<string, Object>;
        mllmObj['thread_num'] = num;
      }
      
      // 写入文件
      let newStr = JSON.stringify(configObj, null, 4);
      let byteStr = util.TextEncoder.create('utf-8').encodeInto(newStr);
      let fileWrite = fs.openSync(cfgPath, fs.OpenMode.WRITE_ONLY | fs.OpenMode.TRUNC);
      fs.writeSync(fileWrite.fd, byteStr.buffer);
      fs.closeSync(fileWrite);
      
      this.output = `更新线程数成功: ${num}\n====== 新配置 ======\n${newStr}`;
    } catch (e) {
      this.output = `更新 config.json 失败: ${e}`;
    }
  }

  updateConfigBackendType(target: string) {
    let value = (target === 'mllm') ? this.mllmBackendTypeInput.trim() : this.backendTypeInput.trim();
    if (value.length === 0) {
      this.output = '请输入有效的 backend_type';
      return;
    }

    let cfgPath = this.modelDir + '/config.json';
    try {
      if (!fs.accessSync(cfgPath)) {
        this.output = `文件不存在: ${cfgPath}`;
        return;
      }

      let fileRead = fs.openSync(cfgPath, fs.OpenMode.READ_ONLY);
      let stat = fs.statSync(cfgPath);
      let buf = new ArrayBuffer(stat.size);
      fs.readSync(fileRead.fd, buf);
      fs.closeSync(fileRead);

      let textDecoder = util.TextDecoder.create('utf-8');
      let content = textDecoder.decodeWithStream(new Uint8Array(buf));
      let configObj = JSON.parse(content) as Record<string, Object>;

      if (target === 'mllm') {
        if (configObj['mllm']) {
          let mllmObj = configObj['mllm'] as Record<string, Object>;
          mllmObj['backend_type'] = value;
        } else {
          this.output = 'config.json 中不存在 mllm 字段';
          return;
        }
      } else {
        configObj['backend_type'] = value;
      }

      let newStr = JSON.stringify(configObj, null, 4);
      let byteStr = util.TextEncoder.create('utf-8').encodeInto(newStr);
      let fileWrite = fs.openSync(cfgPath, fs.OpenMode.WRITE_ONLY | fs.OpenMode.TRUNC);
      fs.writeSync(fileWrite.fd, byteStr.buffer);
      fs.closeSync(fileWrite);

      let label = (target === 'mllm') ? 'mllm.backend_type' : 'backend_type';
      this.output = `更新 ${label} 成功: ${value}\n====== 新配置 ======\n${newStr}`;
    } catch (e) {
      this.output = `更新 config.json 失败: ${e}`;
    }
  }

  async testAndConnectHdc() {
    this.output = `正在请求远端服务执行 HDC 连接测试: ${this.wirelessIp}...`;
    let httpReq = http.createHttp();
    try {
      // 构造 Python 脚本：获取 targets 列表，如果发现其他设备，则使用 hdc tconn IP -rm 断开（或做 hdc kill 清理），随后连接我们指定的 IP
      let pyScript = `import os; targets = os.popen('hdc list targets').read().split(); ` + 
                     `[os.system('hdc kill ' + t) for t in targets if t and t != '${this.wirelessIp}' and '[Empty]' not in t]; ` +
                     `os.system('hdc tconn ${this.wirelessIp}')`;

      let resp = await httpReq.request(`${this.hdcServerIp}/api/run_cmd`, {
        method: http.RequestMethod.POST,
        header: { 'Content-Type': 'application/json' },
        extraData: JSON.stringify({
          cmd: `python -c "${pyScript}"`
        }),
        connectTimeout: 5000,
        readTimeout: 10000,
        expectDataType: http.HttpDataType.STRING,
      });
      if (resp.responseCode === 200) {
        this.output = `远端连接测试请求成功!\n${resp.result}`;
      } else {
        this.output = `请求失败: HTTP ${resp.responseCode}`;
      }
    } catch(err) {
      let e = err as BusinessError;
      this.output = `HDC 请求出错: ${e.message}\n请确保远端服务端点(${this.hdcServerIp}/api/run_cmd) 已运行。`;
    } finally {
      httpReq.destroy();
    }
  }

  // ========== Step 1: Check connection, list files ==========
  async checkServer() {
    this.output = `正在连接 ${this.serverIp} ...`;
    // 每一个httpRequest对应一个HTTP请求任务，不可复用
    let httpReq = http.createHttp();
    try {
      let resp = await httpReq.request(`${this.serverIp}/api/files`, {
        method: http.RequestMethod.GET,
        connectTimeout: 5000,
        readTimeout: 10000,
        expectDataType: http.HttpDataType.STRING,
      });
      if (resp.responseCode !== 200) {
        this.output = `连接失败: HTTP ${resp.responseCode}`;
        return;
      }
      let files: ServerFile[] = JSON.parse(resp.result as string);
      this.serverFiles = files.filter((f: ServerFile) => f.name !== 'serve_model.py');
      this.totalBytesAll = 0;

      let listing = '服务器连接成功!\n\n文件列表:\n';
      listing += '────────────────────────────────────────\n';
      for (let f of this.serverFiles) {
        this.totalBytesAll += f.size;
        let pad = ' '.repeat(Math.max(1, 28 - f.name.length));
        listing += `  ${f.name}${pad}${this.formatSize(f.size)}\n`;
      }
      listing += '────────────────────────────────────────\n';
      listing += `共 ${this.serverFiles.length} 个文件, 总大小:
  ${this.formatSize(this.totalBytesAll)}\n\n`;
      listing += '点击"下载全部"开始下载';
      this.output = listing;
      this.connected = true;
    } catch (err) {
      let e = err as BusinessError;
      this.output = `连接失败: code=${e.code} ${e.message}\n\n请检查:\n1. 服务器 python3
  serve_model.py 是否运行\n2. 防火墙是否开放端口\n3. 手机网络是否可达服务器`;
      this.connected = false;
    } finally {
      httpReq.destroy();
    }
  }

  // ========== Step 2: Stream-download one file ==========
  private downloadOneFile(file: ServerFile, index: number, fileCount: number,
    completedBytes: number): Promise<number> {
    const url = `${this.serverIp}/${file.name}`;
    const savePath = `${this.modelDir}/${file.name}`;

    // Skip if exists with correct size
    try {
      let st = fs.statSync(savePath);
      if (st.size === file.size) {
        this.output = `[${index + 1}/${fileCount}] ${file.name}
  已存在(${this.formatSize(st.size)})，跳过\n` +
          `总进度: ${this.formatSize(completedBytes + file.size)} /
  ${this.formatSize(this.totalBytesAll)}`;
        return Promise.resolve(file.size);
      }
    } catch (e) {
      // not exists
    }

    this.output = `[${index + 1}/${fileCount}] 连接: ${file.name}`;
    let self = this;
    let idx = index;
    let completed = completedBytes;

    return new Promise<number>((resolve) => {
      // 每一个httpRequest对应一个HTTP请求任务，不可复用
      let httpReq = http.createHttp();
      let fileHandle: fs.File;
      let failed = false;
      let resolved = false;

      try {
        this.ensureParentDirs(savePath);
        fileHandle = fs.openSync(savePath, fs.OpenMode.CREATE | fs.OpenMode.WRITE_ONLY |
        fs.OpenMode.TRUNC);
      } catch (e) {
        self.output = `[${idx + 1}/${fileCount}] 创建文件失败: ${file.name}`;
        httpReq.destroy();
        resolve(-1);
        return;
      }

      // Helper: cleanup and resolve
      let finish = (size: number) => {
        if (resolved) return;
        resolved = true;
        httpReq.off('dataReceive');
        httpReq.off('dataReceiveProgress');
        httpReq.off('dataEnd');
        try { fs.closeSync(fileHandle); } catch (e) {}
        httpReq.destroy();
        resolve(size);
      };

      // Subscribe: stream data -> write to file
      httpReq.on('dataReceive', (data: ArrayBuffer) => {
        if (!failed) {
          try {
            fs.writeSync(fileHandle.fd, data);
          } catch (e) {
            failed = true;
          }
        }
      });

      // Subscribe: download progress
      httpReq.on('dataReceiveProgress', (data: http.DataReceiveProgressInfo) => {
        if (failed) return;
        let filePct = data.totalSize > 0 ? Math.floor(data.receiveSize * 100 / data.totalSize)
          : 0;
        let overallRecv = completed + data.receiveSize;
        let overallPct = self.totalBytesAll > 0
          ? Math.floor(overallRecv * 100 / self.totalBytesAll) : 0;
        self.output =
          `[${idx + 1}/${fileCount}] ${file.name}\n` +
            `文件: ${self.formatSize(data.receiveSize)} / ${self.formatSize(data.totalSize)}
  ${filePct}%\n` +
            `总量: ${self.formatSize(overallRecv)} / ${self.formatSize(self.totalBytesAll)}
  ${overallPct}%`;
      });

      // Subscribe: data receive complete
      httpReq.on('dataEnd', () => {
        if (failed) {
          self.output = `[${idx + 1}/${fileCount}] ${file.name} 写入失败`;
          finish(-1);
        } else {
          let fileSize = 0;
          try {
            fs.closeSync(fileHandle);
            fileSize = fs.statSync(savePath).size;
          } catch (e) {}
          self.output = `[${idx + 1}/${fileCount}] ${file.name} 完成
  (${self.formatSize(fileSize)})`;
          if (resolved) return;
          resolved = true;
          httpReq.off('dataReceive');
          httpReq.off('dataReceiveProgress');
          httpReq.off('dataEnd');
          httpReq.destroy();
          resolve(fileSize);
        }
      });

      // Issue stream request
      httpReq.requestInStream(url, {
        method: http.RequestMethod.GET,
        connectTimeout: 60000,
        readTimeout: 7200000, // 2 hours for large files
      }).then((code: number) => {
        if (code !== 200) {
          failed = true;
          self.output = `[${idx + 1}/${fileCount}] ${file.name} HTTP ${code}`;
          finish(-1);
        }
        // if 200, wait for dataEnd
      }).catch((err: BusinessError) => {
        failed = true;
        self.output = `[${idx + 1}/${fileCount}] ${file.name} 错误: code=${err.code}
  ${err.message}`;
        finish(-1);
      });
    });
  }

  // ========== Step 3: Download all files ==========
  async downloadAll() {
    if (this.serverFiles.length === 0) {
      this.output = '请先检查服务器连接';
      return;
    }
    this.downloading = true;
    try { fs.mkdirSync(this.modelDir); } catch (e) {}

    let completedBytes = 0;
    let failed: string[] = [];

    for (let i = 0; i < this.serverFiles.length; i++) {
      let size = await this.downloadOneFile(this.serverFiles[i], i, this.serverFiles.length,
        completedBytes);
      if (size < 0) {
        failed.push(this.serverFiles[i].name);
      } else {
        completedBytes += size;
      }
    }

    if (failed.length === 0) {
      this.output = `全部下载完成!\n模型总大小:
  ${this.formatSize(completedBytes)}\n\n点击"加载模型"开始使用`;
    } else {
      this.output = `${failed.length}个失败: ${failed.join(', ')}\n已下载:
  ${this.formatSize(completedBytes)}\n再次点击可继续(已有文件跳过)`;
    }
    this.downloading = false;
  }

  // ========== UI ==========
  build() {
    Tabs({ barPosition: BarPosition.End }) {
      TabContent() {
        Scroll() {
          Column() {
            Text('MobiInfer LLM Chat')
              .fontSize(26)
              .fontWeight(FontWeight.Bolder)
              .fontColor('#0A59F7')
              .margin({ top: 20, bottom: 20 })
              .textShadow({ radius: 5, color: '#A0B9F7', offsetX: 2, offsetY: 2 })

            Scroll() {
              Text(this.output)
                .fontSize(14)
                .fontFamily('monospace')
                .fontColor('#333333')
                .width('100%')
                .padding(15)
            }
            .constraintSize({ minHeight: 120, maxHeight: 200 })
            .width('95%')
            .backgroundColor('#E6F0FF')
            .borderRadius(12)
            .margin(10)
            .border({ width: 1, color: '#B3CFFF', style: BorderStyle.Solid })

            if (this.debugImagePath !== '') {
              Row() {
                Text('Debug 截图预览:')
                  .fontSize(12)
                  .fontColor('#555555')
                  .margin({ right: 10 })
                Image(this.debugImagePath)
                  .width(120).height(180).objectFit(ImageFit.Contain)
                  .backgroundColor(Color.Black)
                  .borderRadius(8)
                  .onClick(() => { this.debugImagePath = ''; })
              }
              .margin({ top: 10, bottom: 10 })
              .width('95%')
              .padding(10)
              .backgroundColor('#FFFFFF')
              .borderRadius(12)
              .shadow({ radius: 8, color: '#22000000', offsetX: 0, offsetY: 4 })
            }

            Scroll() {
              Text(this.chatHistory)
                .fontSize(15)
                .width('100%')
                .padding(15)
                .lineHeight(22)
                .opacity(this.isThinking ? 0.7 : 1)
                .animation({ duration: 500, curve: Curve.EaseInOut })
            }
            .constraintSize({ minHeight: 200, maxHeight: 350 })
            .width('95%')
            .backgroundColor('#FFFFFF')
            .borderRadius(12)
            .margin(10)
            .shadow({ radius: 10, color: '#1A0A59F7', offsetX: 0, offsetY: 5 })

            Row() {
              TextInput({ placeholder: '输入消息...', text: this.userInput })
                .onChange((val: string) => { this.userInput = val; })
                .layoutWeight(1)
                .height(45)
                .backgroundColor('#F0F5FF')
                .borderRadius(22)
                .margin({ right: 10 })
                .padding({ left: 15, right: 15 })

              Button('发送')
                .height(45)
                .width(80)
                .backgroundColor(this.isThinking ? '#A0B9F7' : '#0A59F7')
                .borderRadius(22)
                .scale({ x: this.buttonScale, y: this.buttonScale })
                .animation({ duration: 200, curve: Curve.FastOutSlowIn })
                .onTouch((event) => {
                  if (event.type === TouchType.Down) this.buttonScale = 0.95;
                  if (event.type === TouchType.Up) this.buttonScale = 1.0;
                })
                .onClick(async () => {
                  if (!this.modelLoaded || this.userInput.length === 0 || this.isThinking) return;
                  let msg = this.userInput;
                  this.userInput = '';

                  // 若已从相册挑选图片，则在文字后追加 <img> 标签一并发送；h/w 固定 600/270
                  // 拼接放在写 chatHistory 之前，这样 User 行也能看到带图片标签的完整内容
                  if (this.pickedImagePath !== '') {
                    msg = `${msg}<img>${this.pickedImagePath}<hw>600,270</hw></img>`;
                  }

                  // 记住写入 User 行之前的 chatHistory 快照，流式时基于快照重建，避免 replace 失配
                  let snapshot = this.chatHistory + `\nUser: ${msg}\nAssistant: `;
                  this.chatHistory = snapshot + '思考中...';
                  this.isThinking = true;

                  try {
                    // 流式：每生成一个 token chunk 就基于快照重建 Assistant 行（不用 replace，避免一次替换后找不到占位符）
                    let streaming = '';
                    let reply = await mnnllm.chatStream(msg, (token: string) => {
                      streaming += token;
                      this.chatHistory = snapshot + streaming;
                    });
                    // 最终用完整结果收尾（回调可能漏掉末尾片段，以 reply 为准）
                    this.chatHistory = snapshot + reply + '\n';
                  } catch(err) {
                    this.chatHistory = snapshot + `[错误] ${err}\n`;
                  } finally {
                    this.isThinking = false;
                  }
                })
            }
            .width('95%')
            .margin({ bottom: 20 })

            Row() {
              Button('从相册选图')
                .onClick(() => { this.pickImageFromAlbum(); })
                .height(45)
                .backgroundColor('#7E57C2')
                .borderRadius(22)
                .layoutWeight(1)
                .margin({ right: 10 })

              if (this.pickedImagePath !== '') {
                Button('取消图片')
                  .onClick(() => {
                    this.pickedImagePath = '';
                    this.debugImagePath = '';
                    this.output = '已取消附加图片，下次发送仅文字';
                  })
                  .height(45)
                  .width(100)
                  .backgroundColor('#9575CD')
                  .borderRadius(22)
              } else {
                Blank().height(0)
              }
            }
            .width('95%')
            .margin({ bottom: 10 })

            Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.SpaceBetween }) {
              Button('加载大模型')
                .onClick(async () => {
                  let cfg = this.modelDir + '/config.json';
                  if (!this.prepareCustomOpp()) {
                    return;
                  }
                  this.output = '加载中，请稍候...';
                  try {
                    this.output = await mnnllm.loadModel(cfg);
                    if (this.output === 'ok') {
                      this.modelLoaded = true;
                    }
                  } catch(err) {
                    this.output = '加载失败: ' + err;
                  }
                })
                .enabled(!this.downloading)
                .height(40)
                .width('30%')
                .backgroundColor(this.modelLoaded ? '#E0E0E0' : '#4CAF50')
                .fontColor(this.modelLoaded ? '#999999' : '#FFFFFF')
                .borderRadius(8)
                
              Button('单轮推理')
                .onClick(async () => {
                  if (!this.modelLoaded) { this.output = '请先加载模型'; return; }
                  this.output = '推理中...';
                  try {
                    this.output = await mnnllm.generate('你好');
                  } catch(err) {
                    this.output = '推理错误: ' + err;
                  }
                })
                .height(40)
                .width('30%')
                .backgroundColor('#2196F3')
                .borderRadius(8)
                
              Button('重置会话')
                .onClick(() => {
                  this.output = mnnllm.reset();
                  this.chatHistory = '';
                  this.pickedImagePath = '';
                  this.debugImagePath = '';
                })
                .height(40)
                .width('30%')
                .backgroundColor('#FF5722')
                .borderRadius(8)
            }
            .width('95%')
            .margin({ bottom: 15 })

            Button('开始智能体执行 (输入框为任务)')
              .width('95%')
              .height(50)
              .backgroundColor('#FF9800')
              .borderRadius(10)
              .fontSize(16)
              .fontWeight(FontWeight.Bold)
              .margin({ bottom: 15 })
              .shadow({ radius: 8, color: '#4DFF9800', offsetX: 0, offsetY: 4 })
              .onClick(async () => {
                if (!this.modelLoaded) {
                  this.output = "请先加载模型后再运行智能体！";
                  return;
                }
                if (this.userInput.length === 0) {
                  this.output = "请在上方文本框输入任务目标，比如: '去淘宝买手机'";
                  return;
                }
                this.llmServer.currentTask = this.userInput;
                this.output = `====== 等待 PC 截图 ======\n当前任务已设定为: ${this.userInput}\nPC 脚本检测到任务后将自动开始。`;
              })

            Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.SpaceBetween, alignItems: ItemAlign.Center }) {
              Button('启动 PC 控制后端 (HDC)')
                .height(45)
                .backgroundColor('#607D8B')
                .borderRadius(10)
                .margin({ right: 10 })
                .layoutWeight(1)
                .onClick(() => {
                  if (!this.modelLoaded) {
                    this.output = "请先加载模型！";
                    return;
                  }
                  this.llmServer.start(9126, this.filesDir, mnnllm as Record<string, Function>, (msg: string) => {
                    this.output = msg;
                    let match = msg.match(/<img>(.*?)<hw>/);
                    if (match && match[1]) {
                      this.debugImagePath = 'file://' + match[1];
                    }
                  }, async (response: string) => {
                       if (this.autoConfirm) {
                         return true;
                       }
                       return new Promise<boolean>((resolve) => {
                           promptAction.showDialog({
                               title: '大模型返回确认',
                               message: '模型推理结果：\n' + response + '\n\n是否同意执行？',
                               buttons: [
                                   { text: '拒绝', color: '#ff0000' },
                                   { text: '同意', color: '#00cc00' }
                               ]
                           }).then((data) => {
                               resolve(data.index === 1);
                           }).catch(() => {
                               resolve(false);
                           });
                        });
                      }); 
                })

              Row() {
                Checkbox({ name: 'autoConfirm', group: 'settings' })
                  .select(this.autoConfirm)
                  .selectedColor('#0A59F7')
                  .onChange((value: boolean) => {
                    this.autoConfirm = value;
                  })
                Text('自动同意').fontSize(14).fontColor('#333')
              }
              .backgroundColor('#F5F5F5')
              .padding(8)
              .borderRadius(8)
            }
            .width('95%')

            Button('Op Precision Test')
              .width('95%')
              .height(44)
              .backgroundColor('#FF9800')
              .borderRadius(10)
              .fontSize(16)
              .margin({ top: 15 })
              .onClick(() => {
                router.pushUrl({ url: 'pages/OpTest' })
              })

            Button('OMC NPU Test (model_omc)')
              .width('95%')
              .height(44)
              .backgroundColor('#4CAF50')
              .borderRadius(10)
              .fontSize(16)
              .margin({ top: 10 })
              .onClick(() => {
                if (this.selectedModelVariant !== 'model_omc') {
                  this.output = '请先切换到 model_omc 模型变体 (上方 Model Variant)';
                  return;
                }
                if (!fs.accessSync(this.modelDir)) {
                  this.output = `model_omc 目录不存在: ${this.modelDir}`;
                  return;
                }
                this.output = '正在运行 OMC NPU 测试...';
                mnnllm.omcTest(this.modelDir)
                  .then((result: string) => { this.output = result; })
                  .catch((err: Error) => { this.output = 'OMC Test 异常: ' + JSON.stringify(err); });
              })

            Button('CANN LLM Plugin 测试 (动态多档 NPU)')
              .width('95%')
              .height(44)
              .backgroundColor('#00897B')
              .borderRadius(10)
              .fontSize(16)
              .margin({ top: 10 })
              .onClick(() => {
                if (!fs.accessSync(this.modelDir)) {
                  this.output = `模型目录不存在: ${this.modelDir}\n请在"高级配置"切换到 model_cann_llm 并下载模型`;
                  return;
                }
                let statusStr = '';
                try {
                  statusStr = mnnllm.getCannPluginStatus();
                } catch (e) {
                  statusStr = 'unknown';
                }
                this.output = `正在运行 CANN LLM Plugin 多档动态测试...\n目录: ${this.modelDir}\n状态: ${statusStr}`;
                mnnllm.cannLlmPluginTest(this.modelDir)
                  .then((result: string) => { this.output = result; })
                  .catch((err: Error) => { this.output = 'CANN LLM Plugin 测试异常: ' + JSON.stringify(err); });
              })

            Button('Runtime Logs')
              .width('95%')
              .height(44)
              .backgroundColor('#607D8B')
              .borderRadius(10)
              .fontSize(16)
              .margin({ top: 10 })
              .onClick(() => {
                router.pushUrl({ url: 'pages/LogView' })
              })

            Blank().height(40)
          }
          .width('100%')
          .backgroundColor('#F7F9FC')
        }.width('100%').height('100%')
      }.tabBar('控制台')

      TabContent() {
        Scroll() {
          Column() {
            Text('高级配置')
              .fontSize(22)
              .fontWeight(FontWeight.Bold)
              .fontColor('#333333')
              .margin({ top: 20, bottom: 15 })

            Scroll() {
              Text(this.output)
                .fontSize(13)
                .fontFamily('monospace')
                .fontColor('#444')
                .width('100%')
                .padding(15)
            }
            .constraintSize({ minHeight: 120, maxHeight: 200 })
            .width('95%')
            .backgroundColor('#E6F0FF')
            .borderRadius(12)
            .margin({ bottom: 20 })

            Column() {
              Flex({ wrap: FlexWrap.Wrap, alignItems: ItemAlign.Center }) {
                Checkbox({ name: 'modelV2' })
                  .select(this.selectedModelVariant === 'modelv2')
                  .selectedColor('#0A59F7')
                  .onChange((value: boolean) => {
                    this.switchModelVariant(value ? 'modelv2' : '');
                  })
                Text('使用 modelv2 文件夹隔离模型').fontSize(15).fontColor('#333')
              }.width('100%').margin({ bottom: 10 })

              Flex({ wrap: FlexWrap.Wrap, alignItems: ItemAlign.Center }) {
                Checkbox({ name: 'modelV3' })
                  .select(this.selectedModelVariant === 'modelv3')
                  .selectedColor('#0A59F7')
                  .onChange((value: boolean) => {
                    this.switchModelVariant(value ? 'modelv3' : '');
                  })
                Text('使用 modelv3 文件夹隔离模型').fontSize(15).fontColor('#333')
              }.width('100%').margin({ bottom: 10 })

              Flex({ wrap: FlexWrap.Wrap, alignItems: ItemAlign.Center }) {
                Checkbox({ name: 'modelV4' })
                  .select(this.selectedModelVariant === 'modelv4')
                  .selectedColor('#0A59F7')
                  .onChange((value: boolean) => {
                    this.switchModelVariant(value ? 'modelv4' : '');
                  })
                Text('使用 modelv4 文件夹隔离模型').fontSize(15).fontColor('#333')
              }.width('100%').margin({ bottom: 8 })

              Flex({ wrap: FlexWrap.Wrap, alignItems: ItemAlign.Center }) {
                Checkbox({ name: 'useOnlineOm' })
                  .select(this.preferOnlineOm)
                  .selectedColor('#FF8800')
                  .onChange((value: boolean) => {
                    this.preferOnlineOm = value;
                    mnnllm.setOmSource(value ? 'online' : 'offline');
                    this.output = value
                      ? '视觉 NPU 分块：优先使用在线缓存的 OM'
                      : '视觉 NPU 分块：优先使用离线编译的 OM';
                  })
                Text('视觉分块优先使用在线缓存的 OM（不勾选则优先用离线 OM）')
                  .fontSize(15).fontColor('#333')
              }.width('100%').margin({ bottom: 8 })

              Flex({ wrap: FlexWrap.Wrap, alignItems: ItemAlign.Center }) {
                Checkbox({ name: 'hiaiPrewarm' })
                  .select(this.hiaiPrewarm)
                  .selectedColor('#4CAF50')
                  .onChange((value: boolean) => {
                    this.hiaiPrewarm = value;
                    mnnllm.setHiaiPrewarm(value, 608);
                    this.output = value
                      ? '视觉 NPU：走 HiAI 路径，加载模型时预编译/加载 OM（首轮图片即可用）'
                      : '视觉 NPU：走 NNRt + 离线 OM 加载路径';
                  })
                Text('视觉分块走 HiAI 路径并在加载模型时预热（默认开，消除首轮图片延迟）')
                  .fontSize(15).fontColor('#333')
              }.width('100%').margin({ bottom: 8 })

              Flex({ wrap: FlexWrap.Wrap, alignItems: ItemAlign.Center }) {
                Checkbox({ name: 'releaseOmBuffer' })
                  .select(this.releaseOmBuffer)
                  .selectedColor('#0A59F7')
                  .onChange((value: boolean) => {
                    this.releaseOmBuffer = value;
                    mnnllm.setOmReleaseBuffer(value);
                    this.output = value
                      ? '加载完 OM 后释放 host 缓冲（省内存）'
                      : '保留 OM host 缓冲（占用更多内存）';
                  })
                Text('加载完 OM 后释放 host 缓冲（默认开，省 ~580MB 内存）')
                  .fontSize(15).fontColor('#333')
              }.width('100%').margin({ bottom: 8 })

              Text('设备内存复用档位（6 个分块需同时常驻，HIGH 占用最少）')
                .fontSize(13).fontColor('#666').width('100%').margin({ bottom: 4 })

              Flex({ wrap: FlexWrap.Wrap, alignItems: ItemAlign.Center }) {
                Checkbox({ name: 'reuseHigh' })
                  .select(this.omMemoryReusePlan === 'high')
                  .selectedColor('#4CAF50')
                  .onChange((value: boolean) => {
                    this.omMemoryReusePlan = value ? 'high' : '';
                    if (value) {
                      mnnllm.setOmMemoryReusePlan('high');
                      this.output = '设备内存复用：HIGH（占用最少，6 分块可共存）';
                    }
                  })
                Text('HIGH').fontSize(15).fontColor('#333').margin({ right: 12 })

                Checkbox({ name: 'reuseLow' })
                  .select(this.omMemoryReusePlan === 'low')
                  .selectedColor('#FF8800')
                  .onChange((value: boolean) => {
                    this.omMemoryReusePlan = value ? 'low' : '';
                    if (value) {
                      mnnllm.setOmMemoryReusePlan('low');
                      this.output = '设备内存复用：LOW（占用较多，单模型性能更好）';
                    }
                  })
                Text('LOW').fontSize(15).fontColor('#333').margin({ right: 12 })

                Checkbox({ name: 'reuseUnset' })
                  .select(this.omMemoryReusePlan === 'unset')
                  .selectedColor('#F44336')
                  .onChange((value: boolean) => {
                    this.omMemoryReusePlan = value ? 'unset' : '';
                    if (value) {
                      mnnllm.setOmMemoryReusePlan('unset');
                      this.output = '设备内存复用：UNSET（NNRt 默认，可能加载到第 4 个失败）';
                    }
                  })
                Text('UNSET').fontSize(15).fontColor('#333')
              }.width('100%').margin({ bottom: 8 })

              Flex({ wrap: FlexWrap.Wrap, alignItems: ItemAlign.Center }) {
                Checkbox({ name: 'modelOmc' })
                  .select(this.selectedModelVariant === 'model_omc')
                  .selectedColor('#4CAF50')
                  .onChange((value: boolean) => {
                    this.switchModelVariant(value ? 'model_omc' : '');
                  })
                Text('model_omc - OMC NPU 模型测试').fontSize(15).fontColor('#333')
              }.width('100%').margin({ bottom: 8 })

              Flex({ wrap: FlexWrap.Wrap, alignItems: ItemAlign.Center }) {
                Checkbox({ name: 'modelCannLlm' })
                  .select(this.selectedModelVariant === 'model_cann_llm')
                  .selectedColor('#00897B')
                  .onChange((value: boolean) => {
                    this.switchModelVariant(value ? 'model_cann_llm' : '');
                  })
                Text('model_cann_llm - CANN LLM Plugin 单Chunk测试').fontSize(15).fontColor('#333')
              }.width('100%').margin({ bottom: 8 })

              Flex({ wrap: FlexWrap.Wrap, alignItems: ItemAlign.Center }) {
                Checkbox({ name: 'modelCannFull' })
                  .select(this.selectedModelVariant === 'model_cann_full')
                  .selectedColor('#00695C')
                  .onChange((value: boolean) => {
                    this.switchModelVariant(value ? 'model_cann_full' : '');
                  })
                Text('model_cann_full - Qwen3-VL-2B 全28层 CANN NPU 多模态').fontSize(15).fontColor('#333')
              }.width('100%').margin({ bottom: 8 })

              Text('modelv2 / modelv3 / modelv4 / model_omc / model_cann_llm / model_cann_full 只能选一个；都不选时使用默认 model 目录')
                .fontSize(13)
                .fontColor('#666')
                .width('100%')
                .margin({ bottom: 15 })

              Flex({ wrap: FlexWrap.NoWrap, alignItems: ItemAlign.Center }) {
                Text('模型下载 IP:').fontSize(14).fontColor('#666').width(95)
                TextInput({ text: this.serverIp })
                  .layoutWeight(1).height(40).backgroundColor('#F0F5FF').borderRadius(8)
                  .onChange((val: string) => { this.serverIp = val; })
              }.width('100%').margin({ bottom: 10 })

              Flex({ wrap: FlexWrap.NoWrap, alignItems: ItemAlign.Center }) {
                Text('HDC远控 IP:').fontSize(14).fontColor('#666').width(95)
                TextInput({ text: this.hdcServerIp })
                  .layoutWeight(1).height(40).backgroundColor('#F0F5FF').borderRadius(8)
                  .onChange((val: string) => { this.hdcServerIp = val; })
              }.width('100%').margin({ bottom: 10 })

              Flex({ wrap: FlexWrap.NoWrap, alignItems: ItemAlign.Center }) {
                Text('无线调试 IP:').fontSize(14).fontColor('#666').width(95)
                TextInput({ text: this.wirelessIp })
                  .layoutWeight(1).height(40).backgroundColor('#F0F5FF').borderRadius(8)
                  .onChange((val: string) => { this.wirelessIp = val; })
              }.width('100%').margin({ bottom: 15 })

              Button('测试远端 HDC 连接')
                .onClick(() => { this.testAndConnectHdc(); })
                .height(45)
                .width('100%')
                .backgroundColor('#FF9800')
                .borderRadius(8)
                .margin({ bottom: 15 })

              Flex({ wrap: FlexWrap.NoWrap, alignItems: ItemAlign.Center }) {
                Text('线程数:').fontSize(14).fontColor('#666').width(60)
                TextInput({ text: this.threadNumInput })
                  .type(InputType.Number)
                  .width(80).height(40).backgroundColor('#F0F5FF').borderRadius(8)
                  .margin({ right: 10 })
                  .onChange((val: string) => { this.threadNumInput = val; })
                
                Button('修改 Config')
                  .onClick(() => { this.updateConfigThreadNum(); })
                  .height(40).layoutWeight(1).margin({ right: 10 }).backgroundColor('#2196F3').borderRadius(8)
                
                Button('查看 Config')
                  .onClick(() => { this.showConfigJson(); })
                  .height(40).layoutWeight(1).backgroundColor('#607D8B').borderRadius(8)
              }.width('100%').margin({ bottom: 10 })

              Flex({ wrap: FlexWrap.NoWrap, alignItems: ItemAlign.Center }) {
                Text('LLM Backend:').fontSize(14).fontColor('#666').width(100)
                TextInput({ text: this.backendTypeInput })
                  .width(80).height(40).backgroundColor('#F0F5FF').borderRadius(8)
                  .margin({ right: 10 })
                  .onChange((val: string) => { this.backendTypeInput = val; })

                Button('修改')
                  .onClick(() => { this.updateConfigBackendType('llm'); })
                  .height(40).layoutWeight(1).backgroundColor('#3F51B5').borderRadius(8)
              }.width('100%').margin({ bottom: 10 })

              Flex({ wrap: FlexWrap.NoWrap, alignItems: ItemAlign.Center }) {
                Text('MLLM Backend:').fontSize(14).fontColor('#666').width(100)
                TextInput({ text: this.mllmBackendTypeInput })
                  .width(80).height(40).backgroundColor('#F0F5FF').borderRadius(8)
                  .margin({ right: 10 })
                  .onChange((val: string) => { this.mllmBackendTypeInput = val; })

                Button('修改')
                  .onClick(() => { this.updateConfigBackendType('mllm'); })
                  .height(40).layoutWeight(1).backgroundColor('#009688').borderRadius(8)
              }.width('100%')
            }
            .width('95%')
            .padding(15)
            .backgroundColor('#FFFFFF')
            .borderRadius(12)
            .shadow({ radius: 8, color: '#1A000000', offsetX: 0, offsetY: 2 })
            .margin({ bottom: 20 })

            Column() {
              Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.SpaceBetween }) {
                Button('检查连接')
                  .onClick(() => { this.checkServer(); })
                  .enabled(!this.downloading)
                  .height(40)
                  .width('30%')
                  .backgroundColor('#4CAF50')
                  .borderRadius(8)
                
                Button('下载全部')
                  .onClick(() => { this.downloadAll(); })
                  .enabled(!this.downloading && this.connected)
                  .height(40)
                  .width('30%')
                  .backgroundColor('#FF5722')
                  .borderRadius(8)
                  
                Button('删除模型')
                  .onClick(() => { this.deleteModelFiles(); })
                  .enabled(!this.downloading)
                  .height(40)
                  .width('30%')
                  .backgroundColor('#F44336')
                  .borderRadius(8)
              }.width('100%').margin({ bottom: 15 })

              Button('仅删当前目录 Config')
                .onClick(() => { this.deleteModelConfigJson(); })
                .enabled(!this.downloading)
                .height(40)
                .width('100%')
                .backgroundColor('#FF7043')
                .borderRadius(8)
                .margin({ bottom: 15 })

              Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.SpaceBetween }) {
                Button('查看模型文件树')
                  .onClick(() => { this.listModelFilesTree(); })
                  .enabled(!this.downloading)
                  .height(40)
                  .width('48%')
                  .backgroundColor('#5C6BC0')
                  .borderRadius(8)

                Button('删 chunk/vision.om')
                  .onClick(() => { this.deleteChunkVisionOmFiles(); })
                  .enabled(!this.downloading)
                  .height(40)
                  .width('48%')
                  .backgroundColor('#8D6E63')
                  .borderRadius(8)
              }.width('100%').margin({ bottom: 15 })

              Button('清理 debug_outputs')
                .onClick(() => { this.deleteDebugOutputs(); })
                .enabled(!this.downloading)
                .height(40)
                .width('100%')
                .backgroundColor('#795548')
                .borderRadius(8)
                .margin({ bottom: 15 })

              Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.SpaceBetween }) {
                Button('列出沙箱图片')
                  .onClick(() => { this.listScreenshots(); })
                  .height(40)
                  .width('48%')
                  .backgroundColor('#E91E63')
                  .borderRadius(8)
                  
                Button('清理截图缓存')
                  .onClick(() => { this.clearScreenshots(); })
                  .height(40)
                  .width('48%')
                  .backgroundColor('#9C27B0')
                  .borderRadius(8)
              }.width('100%')
            }
            .width('95%')
            .padding(15)
            .backgroundColor('#FFFFFF')
            .borderRadius(12)
            .shadow({ radius: 8, color: '#1A000000', offsetX: 0, offsetY: 2 })

            Blank().height(40)
          }
          .width('100%')
          .backgroundColor('#F7F9FC')
        }.width('100%').height('100%')
      }.tabBar('网络与设置')
    }.width('100%').height('100%')
  }
}
