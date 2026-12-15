# 星结卡自动制作

原作者为 teki0815，来源为 [CarolBcsi/Kibo `2d1c854`](https://github.com/CarolBcsi/Kibo/commit/2d1c854)，通过 Kibo PR20 移植。脚本源码单独保留，不参与 Cabbird 默认构建与运行包打包。

## 在 RouteCapture 中使用

在运行包之外准备 Python 环境和脚本，在捕捉页填写完整的外部制作命令，再开启自动制作并设置星结卡数量阈值。每轮结束且卡片数量低于阈值时，打开制作界面，选择精美的星结卡、MAX，点击开始生产四次后退出。命令留空时不会启动助手。

程序按游戏进程 PID 选择窗口，支持日文窗口标题。运行时保持游戏可见且位于前台；失去焦点会停止输入。关闭捕捉或按 End 会取消外部任务及其子进程。

自定义命令可包含 {result}（结果文件路径）。示例：

    "C:/Python312/python.exe" "D:/helpers/cabbird_automation.py" --task craft --once --result {result}

插件自动附加当前游戏的 `--pid` 与等待参数，示例路径需要替换为本机实际路径。

## 从源码运行

在仓库根目录安装 tools/automation_requirements.txt 中的依赖，然后执行：

    py -3 tools/craft_bot/craft_bot.py --probe --pid 1234
    py -3 tools/craft_bot/craft_bot.py --once --pid 1234 --result result.txt

--probe 只截图和识别，不点击；--debug 保存步骤截图。未传 --pid 时按 AzurPromilia 标题查找窗口。

## 模板与日服适配

templates 包含卡片、石头材料、MAX、开始生产和关闭图标。精美和奇特的卡片图标相同，通过右侧石头材料区分。开始生产按钮支持模板及形状识别。

画面归一到 1920×1080，建议 16:9 和默认 UI 缩放。日服实际模板匹配效果仍需在游戏内确认；游戏和工具需要相同权限等级。
