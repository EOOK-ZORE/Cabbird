# DormOutfit

宿舍外观外穿：选中的角色在宿舍以外（大世界、家园）也显示宿舍里的形象，只改本机显示，不发送任何请求，其他玩家看到的仍是原服装

- 没有专属宿舍的角色穿默认睡衣；用着专属宿舍道具的角色，在宿舍场景表可读时穿该道具对应的形象
- 只替换 `TDUnit.get_model` 返回的模型路径，单位 id 不变，大世界动作、技能和战斗保持原样
- 勾选或取消后通过 `PlayerUnitAdapter.RefreshFormation` 重建编队；骑乘中或编队实体正在创建时，等下一次检查再刷新
- 方法与字段全部按名称和类型经 IL2CPP 元数据解析，不使用 RVA、签名或固定偏移，因此不带 Profile

## 宿舍形象数据

`TDHomeDormSceneTable` 只在家园场景加载时才有数据，在大世界里读不到行，所以插件随包附带 `assets/dorm-looks.json`：角色 id → 默认睡衣的单位 id

插件优先读游戏的实时表，读不到该角色的行时才用这份数据。在家园里新角色可以直接显示；在大世界里，`dorm-looks.json` 里没有的角色不会出现在列表中

## 新增角色后更新

游戏新增角色（或调整宿舍睡衣）后，按下面的步骤重新生成 `dorm-looks.json`

1. 准备新版本客户端导出的配置表 JSON 目录，一张表一个文件，需要 `home_dorm_scene.json`、`world_spawner.json` 和 `unit.json`，例如 [AzurPromiliaData](https://github.com/LA-Sakuya/AzurPromiliaData) 的 `JP/tables`
2. 在本插件目录运行生成器：

   ```powershell
   python -I tools/gen_dorm_looks.py <AzurPromiliaData>/JP/tables assets/dorm-looks.json
   ```

   脚本会输出收录的角色数，只依赖 Python 标准库
3. 用 `git diff assets/dorm-looks.json` 确认新增了新角色的 id；已有角色的单位 id 变化时，在游戏里确认一下宿舍形象
4. 提高 `manifest.json` 与 `plugin.cpp` 里的版本号，重新构建：`cmake --build --preset windows-relwithdebinfo --target DormOutfit`，统一打包助手会同步 `assets/`

插件每次加载都重新读取 `assets/dorm-looks.json`，已安装的插件也可以不重新构建：关闭插件或游戏，用新生成的文件覆盖 `Cabbird\plugins\DormOutfit\assets\dorm-looks.json`，再重新打开

普通构建不执行生成器；`tools/` 不进入插件包

## 校验

`tools/check_plugin_i18n.ps1 -Plugin DormOutfit`（仓库根目录）
