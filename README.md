# LUMIX S5 Luminol 插件套件与部署工具 (`lumix-s5-luminol-tools`)

面向 **Panasonic LUMIX DC-S5 / DC-S5D（固件 V2.90）** 与开源框架 **[LumiMod/Luminol](https://github.com/LumiMod/Luminol)（ABI v3.1）** 的独立机内插件扩展包与 Windows 一键部署工具。

---

## 包含的 4 个独立模块（可自由勾选）

| 模块 | 文件名 | 版本 | 简介 |
|---|---|---|---|
| **1. 安全清卡插件** | `cleansd.s5p` | `v1.1.0` | 机内快速清空卡槽 1 / 卡槽 2 的 `DCIM` 与可选 `PRIVATE` 媒体文件，**100% 保留 `S5_DK.BIN`、`MODS\`、`LUT\`、`SFX\` 与配置**；默认跳过机内加锁保护照片，支持随时中止与清完冷重启刷新回放缓存。 |
| **2. 菜单快捷键插件** | `menukey.s5p` | `v1.0.0` | 极简独立插件（`656 B`），在 Luminol「全局设置 → 按键映射」注册 **`唤起 Luminol 菜单`**，支持取景界面按自定义实体键或双键组合一键打开 Luminol（默认不绑定，零冲突）。 |
| **3. 增强版音频库提示音** | `sfx.s5p` | `v2.2.0` | 基于官方 `sfx.s5p` 增强：移除冗余分页、槽位按 `00→27` 顺序排列、支持 `SFX\NAMES.TXT`（UTF-8）中文显示名，扫描 `SFX\` 最多 64 个 WAV，机内定向绑定到任意快门/对焦槽位并自动记忆。 |
| **4. 左侧栏默认焦点优化** | `S5_DK.BIN` | `v1.0.0` | 可选替换 SD 卡核心：进入 Luminol 主菜单默认聚焦左侧一级栏（避免直入 LUT 子项）；部署工具首次替换自动备份原版为 `S5_DK.BAK`，随时可一键还原。 |

---

## 快速使用（推荐普通用户）

1. 前往本仓库 **[Releases](https://github.com/kongbai9420/lumix-s5-luminol-tools/releases/latest)** 下载单文件程序 **`LUMIX_S5_Luminol增强插件工具箱.exe`**（内置全部 4 个模块，无需安装任何运行库）。
2. 将已安装 Luminol（或 S5 助手 3.x）的 SD 卡插入电脑读卡器，双击打开工具：
   - 自动检测可移动磁盘、自动读取 `S5_DK.BIN` 核验 **Luminol ABI v3 兼容性**；
   - 自动解析各模块内嵌版本号（`S5VER1`）并标识 `已是最新` / `可升级` / `未安装`；
   - 按需勾选要部署或卸载/还原的模块，点击 **「一键部署」** 即可。
3. **在线社区音效库 & 本地批量导入**：
   - 点击 **「在线音效库 (试听/导入)」** 实时拉取 [索尼云创社区](https://sony.leonardsaikou.top/sounds) 全部快门/提示音，支持分类筛选、关键词搜索、电脑试听与多选一键下载导入 SD 卡；
   - 点击 **「本地导入 WAV」** 支持多选任意中文文件名 WAV，自动转为 16-bit PCM 单声道、分配安全 8.3 短名写入 `SFX\` 并自动登记中文名到 `SFX\NAMES.TXT`。
4. 内置 **GitHub Releases 自动检查更新与一键自更新**，后续发布新版时程序会自动提示升级。

---

## 源码结构（开发者）

- `源码/plugins/`：3 款机内插件 C 源码（`cleansd.c`、`menukey.c`、`sfx.c`），配合 [LumiMod/Luminol](https://github.com/LumiMod/Luminol) ABI v3 SDK 与 Arm GNU Toolchain (`arm-none-eabi-gcc`) 编译为 `.s5p`。
- `源码/tools/DeployCleanSD.cs` + `app_icon.ico`：Windows 原生 .NET 4.x WPF 增强插件工具箱单文件源码，使用 Windows 自带 `csc.exe` 嵌入编译产物即可生成单文件 `.exe`。

---

## 安全声明与注意事项
- **纯 SD 卡运行，不刷写机身 NAND / EEPROM**：删除 SD 卡对应 `.s5p` 或还原 `S5_DK.BAK` / `sfx.bak` 即可 100% 恢复原样。
- **清卡不可恢复**：使用安全清卡前请务必备份重要照片与视频，首次使用建议先用测试卡验证；清理中途切勿断电或热拔 SD 卡；清理完成后建议按提示重启相机刷新回放缓存。
- 本项目以 **MIT License** 开源，按“现状”提供，作者不对因误操作、异常断电或固件版本差异导致的数据损失承担责任。

## 开源致谢
本项目基于 **[LumiMod/Luminol](https://github.com/LumiMod/Luminol)**（MIT License）的 ABI v3 SDK、安全审计管线与插件架构开发，特此致谢。
