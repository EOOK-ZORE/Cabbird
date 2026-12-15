# 安装与部署

> [!NOTE]
> 本页描述的是**运行包**的形状与启动方式，来源是 [`CMakeLists.txt`](../../CMakeLists.txt)
> 的 install 规则（`COMPONENT GameRuntime`）与 `apps/launcher/main.cpp`。
> **仓库内不启动游戏、不向游戏注入**，所以「附加到真实游戏之后会看到什么」属于用户实机验收项。

## 1. 运行包里有什么

`build.cmd` 最后一步把安装集写进 `.build\windows-vs2022\game-package`，布局是：

```
game-package\
  CabbirdLauncher.exe                 启动器（GUI）
  LICENSE                             AGPL-3.0-only 全文
  NOTICE                              第三方组件声明
  third_party\licenses\*.txt          随包第三方组件的许可文本
  Cabbird\
    Cabbird.Core.dll                  被映射进游戏的宿主映像
    cabbird.ini                       宿主配置
    plugin-repositories.json          第三方插件源（默认关闭）
    locales\host\{en-US,zh-CN,zh-TW}.json   宿主界面文案
    assets\fonts\NotoSansCJKsc-Regular.ttf
    plugins\
      EntityOverlay\{plugin.dll,manifest.json}
      UnityDump\{plugin.dll,manifest.json}
      PlayerCoords\{plugin.dll,manifest.json}
      PlayerTeleport\{plugin.dll,manifest.json}
      FakeUID\{plugin.dll,manifest.json}
      DamageReplay\{plugin.dll,manifest.json,profile\compatibility.profile.json}
      EntityTeleport\{plugin.dll,manifest.json}
      MoveSpeed\{plugin.dll,manifest.json}
      StoryTools\{plugin.dll,manifest.json,profile\compatibility.profile.json}
```

要点：

- 安装集是**白名单**：没有 PDB、没有 `.obj`、没有 `lib`、没有构建目录。
- 包内**不含** `cabbird_inject.exe`、`cabbird-cli.exe`、`cabbird-platform-preview.exe`——
  这三个只在构建树里，是开发工具（`cabbird-cli.exe` 属于 `Tools` 发布组件，
  见[从源码构建](../developer-guide/building.md)）。
- 随包插件共 **12 个**（`Cabbird\plugins\` 下每目录一个 manifest），全部默认不启用；
  安装集由 `CMakeLists.txt` 的 `GameRuntime` 组件决定。
- Unity Dump 同样随包分发，仅在开发者模式下显示。
- 每个内建插件包都带 `locales\zh-CN.json` 与 `locales\zh-TW.json`，跟随宿主的语言选择；需要兼容资料的插件还带 `profile\`。
- 项目本体以 **AGPL-3.0-only** 发布（包内 `LICENSE`），各插件 manifest 也声明 `AGPL-3.0-only`；
  随包第三方组件的声明与许可文本在 `NOTICE` 与 `third_party/licenses/`。

## 2. 放到哪里

将完整运行包解压到任意目录，保持 `CabbirdLauncher.exe` 与 `Cabbird\` 文件夹同级。
启动器始终从旁边的 `Cabbird\` 加载 Core，并在该目录的 `cabbird.ini` 中读写宿主设置。
切换客户端或游戏目录时，仍共用这份运行包与配置。

正常使用无需将 Cabbird 放进游戏目录，也不会自动安装到游戏目录。
手动把完整运行包放到游戏目录仍可使用，但启动器只加载自己旁边的 `Cabbird\`；
该目录缺少 `Cabbird.Core.dll` 时会提示不可用，需要重新完整解压运行包。

`<游戏目录>` 指包含 `AzurPromilia.exe`（日服为 `AzurPromiliaJP.exe`）的那个目录，启动器对话框
会按当前所选客户端把文件名写进提示里。

## 3. 提权

- `CabbirdLauncher.exe` 被声明为**需要管理员权限**：CMake 对 `cabbird_launcher` 施加了
  提权链接选项（`CMakeLists.txt` 约 1216–1247 行）。启动器本身还有一层保险：
  若当前令牌未提权，它会用 `ShellExecuteExW(..., L"runas", ...)` 重新拉起自己。
- `cabbird_inject.exe`（CLI）**刻意不提权**，原因写在同一段注释里：脚本化运行不该被 UAC 打断，
  而注入自建靶子本来就不需要提权。

## 4. 启动与附加

启动器的 **启动** 页默认直接启动游戏，并向这次新建的游戏进程加载 Core。操作步骤：

1. 在顶部切换 **CN / Global / Japan**，再**选择游戏目录**；每服的目录和所选客户端分别保存；
2. **直接启动游戏** 默认开启；需要通过官方启动器更新或启动时，关闭此项，并确认 **启动器目录**：国服/国际服是 `launcher.exe`，日服是
   `AZUPRO_JP_Gamelauncher.exe`，路径不对时重新选择；
   若启动时弹出文件选择框，先选择对应的官方启动器，再点击启动按钮；
3. 确认游戏已退出，点 **启动并附加**；
4. Cabbird 等待新游戏进程并加载 Core；若关闭了 **直接启动游戏**，需在官方启动器中启动游戏。

日服由 Yostar 官方启动器（`AZUPRO_JP_Gamelauncher.exe`）安装，Cabbird 会从机器级注册表
识别它，并在同级 `AZUPRO_JP` 目录中查找游戏。日服尚未下载完成时按钮显示 **打开日服启动器**，
点它先完成下载；下载完成后，在 Cabbird 的 **启动** 页点击进程状态旁的刷新按钮
以发现并保存游戏目录，识别成功后按钮切换为 **启动并附加**。

进程状态自动刷新，也可以点击刷新按钮。检测到游戏正在运行时，启动操作不可用，退出游戏后可重新启动。

附加成功后宿主是否发布全部服务、界面是否出现，取决于游戏版本与配置，需要实机确认。
开发者侧的构建、平台预览与渲染 fixture 见[开发者文档](../developer-guide/README.md)。

## 5. 升级与卸载

- **升级**：重新构建/解压新包，覆盖 `Cabbird\` 目录即可；`Cabbird\config\plugin-enablement.json`
  记录插件启用状态，覆盖时注意保留（若你想保留原状态）。
- **卸载**：删掉 `Cabbird\` 目录与 `CabbirdLauncher.exe`。宿主不写注册表，
  配置文件都在自己的目录里。

## 6. 首次运行会创建什么

| 文件 | 何时出现 | 内容 |
|---|---|---|
| `Cabbird\config\plugin-enablement.json` | 宿主首次扫描插件后 | 每个插件的启用状态与 `defaultEnabled` |
| `Cabbird\cabbird-runtime.log` | 宿主启动即写 | Core 生命周期日志 |
| `Cabbird\cabbird-platform.log` | 平台界面/渲染后端写 | 界面与嵌入渲染日志 |
| `Cabbird\cabbird-pipe-error.log` | 诊断管道出错时 | 管道错误 |

日志排查看[故障排查与 FAQ](troubleshooting.md)。
