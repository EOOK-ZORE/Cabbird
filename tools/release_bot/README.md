# 奇波自动放生

原作者为 teki0815，来源为 [CarolBcsi/Kibo `2d1c854`](https://github.com/CarolBcsi/Kibo/commit/2d1c854)，通过 Kibo PR20 移植。脚本源码单独保留，不参与 Cabbird 默认构建与运行包打包。

## 在 RouteCapture 中使用

在运行包之外准备 Python 环境和脚本，在捕捉页填写完整的外部放生命令，再设置仓库数量阈值及放生资质。默认只选择 t1、t2；t1 至 t5 对应从低到高五档资质。命令留空时不会启动助手。

程序按游戏进程 PID 选择窗口，支持日文窗口标题。运行时保持游戏可见且位于前台；失去焦点会停止输入。关闭捕捉或按 End 会取消外部任务及其子进程。

自定义命令可包含 {result}（结果文件路径）和 {talents}（逗号分隔的资质）。示例：

    "C:/Python312/python.exe" "D:/helpers/cabbird_automation.py" --task release --once --result {result} --talents "{talents}"

插件自动附加当前游戏的 `--pid` 与等待参数，示例路径需要替换为本机实际路径。

## 从源码运行

在仓库根目录安装 tools/automation_requirements.txt 中的依赖，然后执行：

    py -3 tools/release_bot/release_bot.py --probe --pid 1234
    py -3 tools/release_bot/release_bot.py --once --pid 1234 --result result.txt --talents t1,t2

--probe 只截图和识别，不点击。--debug 保存步骤截图。未传 --pid 时按 AzurPromilia 标题查找窗口。

独立监听日志仍可使用 --auto-log <kibo.log>；--catch-toggle-key f8 可在独立自动模式开始、结束时切换捕捉快捷键。RouteCapture 集成调用无需日志监听或该快捷键参数。

## 模板与流程

打开奇波小屋后，进入放生和快速选择，重置筛选、选择所有小屋及资质，确认筛选后确认放生并退出。必须识别到筛选及最终确认按钮才会继续，失败返回 fail；RouteCapture 对运行失败暂停一分钟再重试。

templates 中包含放生、快速选择、重置、所有小屋、五档资质和确认图标。画面归一到 1920×1080，建议 16:9 和默认 UI 缩放。图标识别已按日服窗口定位适配，日服实际模板匹配效果仍需在游戏内确认。游戏和工具需要相同权限等级。
