// Keep downloads pinned to a verified release; never guess the latest asset name.
export const CODEX_BRIDGE_VERSION: string = '1.1.17';
export const CODEX_BRIDGE_TAG: string = 'codex-bridge-v' + CODEX_BRIDGE_VERSION;
export const CODEX_REPOSITORY_URL: string = 'https://github.com/doulujiyao12/mobiinfra-oh';
export const CODEX_RELEASE_URL: string = CODEX_REPOSITORY_URL + '/releases/tag/' + CODEX_BRIDGE_TAG;
const DOWNLOAD_ROOT: string = CODEX_REPOSITORY_URL + '/releases/download/' + CODEX_BRIDGE_TAG + '/';
// Guides can be corrected independently of the versioned installation packages.
const GUIDE_ROOT: string = CODEX_REPOSITORY_URL + '/blob/coevomind-app/docs/codex/';

export enum CodexHelpSection { Download = 'download', Connect = 'connect', Tailscale = 'tailscale' }
export enum CodexPlatform { Windows = 'windows', Mac = 'macos', Linux = 'linux' }
export interface CodexHelpParams { section: string; }
export interface CodexDownload {
  id: string;
  title: string;
  detail: string;
  filename: string;
  url: string;
}
export interface CodexGuideStep { title: string; body: string; command: string; emphasis?: string; }
export interface CodexHelpLink { title: string; url: string; }
export interface CodexGuide {
  id: string;
  title: string;
  intro: string;
  notice: string;
  steps: CodexGuideStep[];
  notes: string[];
  links: CodexHelpLink[];
}

export function codexGuideText(guide: CodexGuide): string {
  const lines: string[] = [guide.title, '', guide.intro, '', guide.notice];
  guide.steps.forEach((step: CodexGuideStep, index: number) => {
    lines.push('', (index + 1).toString() + '. ' + step.title, step.body);
    if (step.emphasis) { lines.push(step.emphasis); }
    if (step.command) { lines.push('', step.command); }
  });
  if (guide.notes.length > 0) {
    lines.push('', '常见问题与注意事项');
    guide.notes.forEach((note: string) => { lines.push('- ' + note); });
  }
  if (guide.links.length > 0) {
    lines.push('', '相关链接');
    guide.links.forEach((link: CodexHelpLink) => { lines.push(link.title + '：' + link.url); });
  }
  return lines.join('\n');
}

function download(id: string, title: string, detail: string, filename: string): CodexDownload {
  return { id: id, title: title, detail: detail, filename: filename, url: DOWNLOAD_ROOT + filename };
}

export function codexDownloads(): CodexDownload[] {
  return [
    download('windows', 'Windows', 'x64 · 安装向导', 'ClawMate-Codex-' + CODEX_BRIDGE_VERSION + '-win-x64.exe'),
    download('macos', 'macOS · M 系列', 'Apple Silicon · 解压后移入应用程序',
      'ClawMate-Codex-' + CODEX_BRIDGE_VERSION + '-darwin-arm64-unsigned.zip'),
    download('macos-intel', 'macOS · Intel', 'Intel 芯片 · 解压后移入应用程序',
      'ClawMate-Codex-' + CODEX_BRIDGE_VERSION + '-darwin-x64-unsigned.zip'),
    download('linux', 'Linux · CLI', 'x64 · 适合云服务器',
      'ClawMate-Codex-Terminal-' + CODEX_BRIDGE_VERSION + '-linux-x64.tar.gz'),
    download('linux-desktop', 'Linux · 桌面', 'x64 · 解压后启动，需要图形环境',
      'ClawMate-Codex-' + CODEX_BRIDGE_VERSION + '-linux-x64-unsigned.tar.gz'),
    download('windows-cli', 'Windows · CLI', 'x64 · 终端便携版',
      'ClawMate-Codex-Terminal-' + CODEX_BRIDGE_VERSION + '-win32-x64.zip')
  ];
}

export const CODEX_DOWNLOAD_NOTICE: string = '请先在电脑安装 Codex 桌面版或 CLI，再下载与你电脑芯片匹配的连接器。安装包未签名，Mac 未公证。';
export const CODEX_PAIRING_NOTE: string = '配对码 5 分钟内有效，只能使用一次。请粘贴完整配对信息或导入配对文件；证书指纹不是 token。不要公开配对码和文件。';
export const CODEX_WINDOWS_SHARE_RESTART: string = '重启并共享';
export const CODEX_MAC_SHARE_RESTART: string = '重启 ChatGPT 并启用共享';
const DESKTOP_SHARING_PATH: string = 'ClawMate Codex → 连接设置 → 桌面会话共享';
const REOPEN_SHARED_SESSION: string = '共享就绪后，先在电脑打开原会话，再从手机左上角菜单的「电脑会话」选择同一条。';
export const CODEX_DESKTOP_SHARING_HELP: string = '请先在电脑确认当前任务状态。任务结束后，在电脑打开下面的入口。\n\n' +
  DESKTOP_SHARING_PATH + '\nWindows 点击「' + CODEX_WINDOWS_SHARE_RESTART + '」。\nmacOS 点击「' +
  CODEX_MAC_SHARE_RESTART + '」。\n\n' + REOPEN_SHARED_SESSION;

const DESKTOP_NOTES: string[] = [
  CODEX_PAIRING_NOTE,
  '新任务默认「允许工作目录内修改」和「帮我批准」。可在会话右上角切换文件访问范围和批准方式。',
  '左上角菜单 → 电脑会话，可查看已授权项目的已有会话。实时共享需要原 Codex 后台在线且协议兼容；仅登录同一账号不会同步另一台电脑的历史。',
  '连接超时先确认电脑在线、服务已启动、手机能访问所选地址，可信网络的防火墙允许该端口。跨网络请先完成 Tailscale 组网。IP 变化后，空闲时重启服务并重新配对。',
  '窗口关闭时选择「隐藏窗口」可保留连接；选择「关闭应用」、休眠或关机会中断连接。升级前先结束任务并退出旧版，已有配置与配对数据会保留。'
];

function desktopGuide(platform: CodexPlatform): CodexGuide {
  const mac: boolean = platform === CodexPlatform.Mac;
  const platformName: string = mac ? 'macOS' : 'Windows';
  const steps: CodexGuideStep[] = [
    { title: '安装连接器', body: mac ?
      '在苹果菜单 → 关于本机查看芯片：M 系列选择 Apple Silicon（arm64），Intel 处理器选择 Intel（x64）。从本项目的 GitHub Release 下载对应 ZIP，解压后将 ClawMate Codex.app 移入「应用程序」。' :
      '下载 Windows EXE，按安装向导完成安装，打开 ClawMate Codex。若系统提示未知发布者，请核对来源和校验值后再决定是否继续。', command: '' }
  ];
  if (mac) {
    steps.push({ title: '打开应用（提示「已损坏」时）',
      body: '将 ClawMate Codex.app 放入「应用程序」，打开「终端」执行下面两行命令。如果遇到问题，可以让 Agent 帮忙安装该应用。',
      command: 'xattr -dr com.apple.quarantine "/Applications/ClawMate Codex.app"\nopen "/Applications/ClawMate Codex.app"' });
  }
  steps.push(
    { title: '连接 Codex 账号', body: '连接器会查找电脑上已安装的 Codex。找不到时，在「Codex 账号」点击「选择 Codex 程序」。需要登录时，点击「使用浏览器登录」并在官方页面完成授权。', command: '' },
    { title: '选择允许操作的目录', body: '点击「选择项目」，添加实际项目文件夹。保留「局域网 · 自动安全配对」，监听范围选择「允许局域网 / 远程设备访问」，保存设置。只添加你希望手机操作的项目。', command: '' },
    { title: '启动手机连接', body: '点击「启动手机连接」，确认服务已启动。同一地点连接时，手机和电脑需接入同一个可互访的 Wi-Fi。局域网 IP 变更后需要重新配对。默认端口为 8787，以电脑实际显示为准。',
      emphasis: '异地连接或局域网 IP 经常变化时，建议先按 Tailscale 教程组网。', command: '' },
    { title: '生成配对二维码', body: '在电脑「手机配对」选择手机能访问的本机地址：同一 Wi-Fi 选局域网 IP，Tailscale 选 100 开头的 IP。点击「生成配对信息」，保持二维码页面打开。', command: '' },
    { title: '手机扫码或粘贴配对', body: '手机打开 Codex → 创建连接 → 扫描二维码，核对电脑名称和地址后连接。也可导入电脑导出的配对文件，或粘贴完整配对信息；不要填写「连接保护」里的指纹。', command: '' },
    { title: '开始第一条任务', body: '连接后选择项目，发送「概括这个项目的结构」。之后可在「我的连接」轻点电脑重连，右侧菜单可断开或删除连接。电脑端连接器需保持运行。', command: '' },
    { title: '开启桌面会话共享', body: '在电脑打开「' + DESKTOP_SHARING_PATH + '」，等当前任务结束后点击「' +
      (mac ? CODEX_MAC_SHARE_RESTART : CODEX_WINDOWS_SHARE_RESTART) + '」。桌面未运行时选择「' +
      (mac ? '以共享模式打开 ChatGPT' : '以共享方式打开') + '」。' + REOPEN_SHARED_SESSION,
      emphasis: mac ? '如果 ChatGPT 没有自动退出，在电脑按 ⌘Q，ClawMate 会继续打开。' :
        '如果状态显示「待确认」，先打开 Codex 主窗口，再回到 ClawMate 点「重新检查」。', command: '' }
  );
  const links: CodexHelpLink[] = [{ title: '下载连接器', url: CODEX_RELEASE_URL },
    { title: '网页版指南', url: GUIDE_ROOT + platform + '.md' }];
  if (mac) {
    links.push({ title: 'Apple 官方：打开未公证的 App', url: 'https://support.apple.com/zh-cn/102445' });
  }
  return {
    id: platform, title: platformName + ' 连接指南',
    intro: '在电脑安装 Codex 桌面版或 CLI，再安装 ClawMate Codex 连接器。选好项目后，用手机扫码配对。',
    notice: mac ? '支持 Apple Silicon（M 系列）和 Intel 芯片。当前应用未签名、未公证。' :
      '适用于 Windows x64。当前安装包未签名，请先核对 Release 中的 SHA256。',
    steps: steps,
    notes: DESKTOP_NOTES,
    links: links
  };
}

function linuxGuide(): CodexGuide {
  const filename: string = 'ClawMate-Codex-Terminal-' + CODEX_BRIDGE_VERSION + '-linux-x64.tar.gz';
  return {
    id: 'linux', title: 'Linux CLI 连接指南',
    intro: '适用于 x64 Linux 服务器，无需桌面环境。下面命令在服务器执行；把项目目录和示例 IP 换成自己的实际值。',
    notice: '请先安装 Codex CLI，再以持有项目和原 Codex 会话的普通用户运行连接器。请保留解压后的 bin、runtime 和 host 目录。',
    steps: [
      { title: '下载并解压', body: '下载终端版，先比对 Release 的 SHA256 校验清单，再解压到用户目录。目标目录应为空；升级时先结束任务并退出旧服务。', command:
        'curl -fL --retry 3 -o ' + filename + ' \\\n  ' + DOWNLOAD_ROOT + filename + '\nmkdir -p "$HOME/ClawMate-Codex"\ntar -xzf ' + filename + ' -C "$HOME/ClawMate-Codex"\ncd "$HOME/ClawMate-Codex"' },
      { title: '配置工作目录', body: '将 /absolute/project 替换为服务器已有项目的绝对路径，电脑名称可自定义。该步骤只配置桥接，不会新建或克隆项目。', command:
        './bin/clawmate-codex setup --project /absolute/project --name MyServer --host 0.0.0.0 --port 8787' },
      { title: '登录 Codex', body: '终端会显示官方验证网址和一次性登录码。在自己的手机或电脑浏览器打开该网址，输入码并完成授权，等待终端显示登录成功。不要把登录码发给其他人。', command: './bin/clawmate-codex login' },
      { title: '启动并查看地址', body: '确认服务器和手机网络可互访。启动后用 status 查看实际监听地址和网络状态。',
        emphasis: '连接异地服务器时，建议先按 Tailscale 教程组网。', command:
        './bin/clawmate-codex start\n./bin/clawmate-codex status' },
      { title: '导出一次性配对信息', body: '将下方示例 100.101.102.103 替换为 status 中服务器本机的 Tailscale IPv4；同一 Wi-Fi 可用局域网 IP。这里填写服务器地址，不是手机地址。', command:
        './bin/clawmate-codex pair --origin https://100.101.102.103:8787 --output phone.clawmate-codex-pair.json\ncat phone.clawmate-codex-pair.json' },
      { title: '手机完成配对', body: '复制上一步输出的完整 JSON，手机打开 Codex → 创建连接 → 粘贴配对信息，粘贴后连接。也可把配对文件安全传到自己的手机，再「导入配对文件」。过期则重新运行 pair。', command: '' },
      { title: '共享终端会话（可选）', body: '要在手机和终端接续同一会话，请另开终端，进入连接器已授权的项目目录。使用同一 Linux 用户和同一 CODEX_HOME，运行以下命令。看到后台版本后继续。', command:
        'codex app-server daemon start\ncodex app-server daemon version' },
      { title: '打开同一会话', body: '运行下方命令选择已有会话。unix:// 连接本机共享后台。若原会话由独立终端独占，先等当前一轮完成，再正常退出原会话。手机进入「Codex → 电脑会话」选择同一条，看到「与电脑实时共享当前会话」即可确认接入。', command:
        'codex resume --remote unix://\n# 已知会话 ID：codex resume --remote unix:// 会话ID\n# 新建共享会话：codex --remote unix://' },
      { title: '开始任务与维护', body: '手机选择项目并发送任务。用 devices 查看已配对设备；stop 在任务执行或待审批时会拒绝停服，先在手机结束任务。quit 会退出后台并中断独立任务。仅关闭 SSH 窗口不会主动停止已经启动的后台。', command:
        './bin/clawmate-codex status\n./bin/clawmate-codex devices\n# 空闲时停止连接服务\n./bin/clawmate-codex stop\n# 确认要退出后台时\n./bin/clawmate-codex quit' }
    ],
    notes: [CODEX_PAIRING_NOTE,
      'Codex CLI 安装在自定义位置时，可以在首次启动连接器前用 CLAWMATE_CODEX_EXECUTABLE 指定 Codex 可执行文件的绝对路径。',
      '共享需要 Codex CLI 支持 app-server daemon 和 --remote unix://。使用容器时，终端和连接器还需能访问同一个本地套接字。',
      'Tailscale 使用用户态模式且未显示 100 开头地址时，可在首次启动后台前设置 CLAWMATE_TAILSCALE_SOCKET=/实际路径/tailscaled.sock。已有后台须在空闲时先退出，才会继承新环境变量。',
      '新任务默认「允许工作目录内修改」和「帮我批准」。超时检查网络、status、服务端口与 Tailscale 策略；不要通过关闭 TLS 校验解决证书错误。'
    ],
    links: [{ title: '下载终端版连接器', url: CODEX_RELEASE_URL }, { title: '网页版指南', url: GUIDE_ROOT + 'linux.md' }]
  };
}

export function codexConnectionGuide(platform: CodexPlatform): CodexGuide {
  return platform === CodexPlatform.Linux ? linuxGuide() : desktopGuide(platform);
}

export function codexTailscaleGuide(): CodexGuide {
  return {
    id: 'tailscale', title: 'Tailscale 组网教程',
    intro: '把手机和电脑、云服务器加入同一个虚拟局域网，即使不在同一个 Wi-Fi 下，也能互相连接。',
    notice: '鸿蒙手机可以通过卓易通安装 Tailscale，使用微软或 Apple 账号登录，无需翻墙。',
    steps: [
      { title: '电脑安装 Tailscale', body: 'Windows / macOS 从 Tailscale 官网下载安装。Linux 服务器可使用下方命令安装并启动，或查看 Linux 官方安装指南。', command:
        'curl -fsSL https://tailscale.com/install.sh | sh\nsudo tailscale up' },
      { title: '手机通过卓易通安装', body: '在鸿蒙手机上打开卓易通，搜索并安装 Tailscale，安装后打开。', command: '' },
      { title: '两端登录同一个账号', body: '电脑和手机都选择微软或 Apple 登录，并使用同一个账号。手机按提示允许 VPN 连接，保持 Tailscale 开启。两端请选择相同的登录方式。', command: '' },
      { title: '确认已加入同一网络', body: '登录后，在 Tailscale 设备列表中能看到电脑和手机，且两台设备都显示在线，即表示已加入同一个虚拟局域网。设备地址通常以 100. 开头。', command: '' }
    ],
    notes: [],
    links: [{ title: 'Tailscale 官方下载与安装', url: 'https://tailscale.com/docs/install' },
      { title: 'Linux 官方安装指南', url: 'https://tailscale.com/docs/install/linux' },
      { title: '网页版组网教程', url: GUIDE_ROOT + 'tailscale.md' }]
  };
}

export function codexHelpSection(value: string): CodexHelpSection {
  if (value === CodexHelpSection.Download) { return CodexHelpSection.Download; }
  if (value === CodexHelpSection.Tailscale) { return CodexHelpSection.Tailscale; }
  return CodexHelpSection.Connect;
}
