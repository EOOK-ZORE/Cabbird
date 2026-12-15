# 稀有度扫描（RarityScan）

扫描《蓝色星原：旅谣》整张地图上的野生奇波，显示稀有度，并提供逐个传送和捕捉操作。

## 安装

1. 解压本包
2. 把整个 `RarityScan` 文件夹放进工具箱的 `plugins` 目录：

   ```text
   <蓝原工具箱>\Cabbird\plugins\RarityScan\
       plugin.dll
       manifest.json
       locales\zh-CN.json
       locales\zh-TW.json
       assets\map-data.json
       profile\compatibility.profile.json
   ```

3. 编辑 `<蓝原工具箱>\Cabbird\config\plugin-enablement.json`，在 `plugins` 里加入以下条目，并按 JSON 格式补上相邻条目间的逗号：

   ```json
   "carolbicsi.rarity-scan": true
   ```

4. 启动游戏，在游戏里按 `Insert` 打开工具箱

工具箱会检测插件包变化并自动加载。

## 用法

**扫描**：进入游戏后打开「稀有度扫描」，点击「扫描」。收集物目录是独立扫描，默认关闭，开启后会增加扫描时间。

**扫描快捷键**：点击扫描按钮旁的按键按钮绑定，窗口关闭时也能扫描。`Backspace` 清除绑定，`Esc` 取消，默认不绑定。

**扫描全图奇波**：自动传送到地图记录中的奇波组，等待区域加载后重新扫描，完成或点击停止后返回起点。「扫描晚上的全图奇波」只遍历记录中标为夜间的点位，用于夜间补漏；它不会改变游戏时间。

**清空地图记录（重新扫）**：清除已有记录后重扫，适合点位记录需要更新时使用。

**筛选**：

- 稀有度分类支持普通、异色、闪光、闪光异色、星彩、闪光星彩，默认全选
- 名字搜索支持中文、拼音和首字母，例如 `xiao`、`xfd`；名字方格点击一次筛选，再点一次取消
- 「同时显示已抓走的奇波」默认关闭；「只显示当前地图的奇波」默认开启，也可选择显示其他地图
- 「优先显示还没抓满的奇波」按图鉴编号排列未抓满目标
- 点击表格的类别、已抓 N/M、完成状态、来源、地图列标题可打开对应筛选，结果每页显示 10 行

设置修改后自动保存。

**传送**：点击目标行的「传送」到达其世界坐标。其他地图目标的按钮置灰，先切换到对应地图再操作。

**捕捉**：先在游戏内选择捕捉卡，再点击当前地图目标行的「捕捉」。插件沿用游戏当前选卡，先传送到目标位置，在附近查找符合该行身份、种类和稀有度的活体，再靠近目标发起捕捉。

一次点击最多尝试 10 次，未找到目标也计为一次；每次发起前重新确认目标并在需要时靠近，重试间隔为 1 秒。捕捉未成功且前一事务已完成结算后，才在剩余次数内重试；等待超时会取消该次尝试并继续跟踪服务端响应及退款，尚未结清时不重发。服务器返回明确错误时结束。宠物背包已满会在窗口提示，其他详细失败原因写入日志。

## 说明

- 扫描读取游戏配置表、服务器同步和现场奇波；捕捉由用户点击目标行发起
- 稀有度与游戏枚举一致：0 普通 / 1 异色 / 2 闪光 / 3 闪光异色 / 4 星彩 / 5 闪光星彩
- 随包 `assets/map-data.json` 提供各组成员出生点，`night` 标记夜间成员，`boss` 标记首领点位
- 捕捉逻辑由 C++ 状态机执行，通过 IL2CPP 元数据解析游戏的捕捉对象、当前捕捉卡和网络协议类型，不执行 Lua 脚本；接口形状或响应保留条件不匹配时结束并记录原因
- 捕捉卡请求、捕捉结果与结算分别跟踪；存在尚未确认的服务端事务时保留请求所有权，不直接重发。停用或热重载时通过 Game 生命周期清理，清理尚未完成则由宿主隔离该代插件
- 需要宿主提供 IL2CPP V2 与 Game 生命周期服务
- `profile/compatibility.profile.json` 提供怪物创建记录布局，宿主加载后由插件校验；布局不适配时扫描显示不可用原因
- 确认捕获后，稀有奇波标记为已捕获；普通点位暂时隐藏 10 分钟，首领点位暂时隐藏 1 分钟
- 累积结果保存在 `<蓝原工具箱>\Cabbird\state\plugins\carolbicsi.rarity-scan\rarity-scan-cache.json`，重启后继续读取；切换地图后可重新扫描

## 许可

本插件使用 Cabbird 的 SDK 头文件（AGPL-3.0-only），因此以 **AGPL-3.0-only** 授权。
源码位于本目录，可通过仓库的 Windows CMake 预设构建。

Copyright (C) 2025 RarityScan contributors

This program is free software: you can redistribute it and/or modify it under
the terms of the GNU Affero General Public License as published by the Free
Software Foundation, either version 3 of the License, or (at your option) any
later version.

This program is distributed in the hope that it will be useful, but WITHOUT ANY
WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A
PARTICULAR PURPOSE. See the GNU Affero General Public License for more details.

You should have received a copy of the GNU Affero General Public License along
with this program. If not, see <https://www.gnu.org/licenses/>.
