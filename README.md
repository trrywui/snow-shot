# Snow Shot

由 **trrywui** 维护的 Snow Shot Intel macOS 兼容分支，基于
[mg-chao/snow-apps](https://github.com/mg-chao/snow-apps)，保留截图、标注、贴图及完整版本的其他功能。
本分支独立发布，不是上游官方发行版。

## 下载和安装

从 [GitHub Releases](https://github.com/trrywui/snow-shot/releases) 下载 DMG，打开后将
**Snow Shot.app** 拖到“应用程序”。首次启动按提示授予屏幕录制、辅助功能等所需权限。

- 支持 **Intel / x86_64，macOS 14.4 及以上**。
- 已发布版本为 [1.1.9+up.1.6.9](https://github.com/trrywui/snow-shot/releases/tag/v1.1.9%2Bup.1.6.9)。
- 当前源码为 **1.1.10+up.1.9.6** 候选版，基于上游 `7413717f19dd`，尚未发布。
- Bundle ID：`io.github.trrywui.snowshot`。
- Apple Silicon 不在当前发布包的支持范围内；不声明其他机器已经过交互验证。
- 复用固定维护版签名身份，未进行 Apple 公证；正常覆盖升级保持应用身份，权限继承仍由系统决定。

应用使用独立配置和历史，不自动迁移旧个人兼容版或官方版数据。
首次从旧个人兼容版或官方版切换时，由用户自行处理旧版。

**试用 1.1.10 前，请先正常退出并备份完整数据目录和旧应用。** 新版可以读取旧贴图和
截图历史，重新保存后使用新的绘图格式。旧版无法读取这些新格式。如需回退，请退出新版，
单独保留升级后的数据，再一起恢复旧应用和升级前的数据备份。详见[升级说明](docs-macos14-personal.md#升级与回退)。
构建脚本不会安装、卸载应用，也不会清理已安装应用的数据。

## 更新与默认行为

采用手动更新，请从本仓库 Release 下载新版。应用不会查询上游安装包，避免安装要求更高系统版本的官方包。

- 保留手动 OCR、二维码识别，默认关闭自动贴图 OCR 和截图自动二维码识别，可在设置中开启。
- 新配置默认不启用登录时启动；现有登录项以系统状态为准，可在设置中管理。
- 本地 MCP 桥接未编入此发布配置。
- 保留 macOS 截图交互 30 Hz 上限和放大镜装饰缓存。双击贴图默认切换缩略模式。
- 普通截图在取帧前核对活动屏幕 ID，处理唤醒后显示器尺寸不变、ID 已变化的情况。
- macOS 14 不调用 macOS 15 新增的鼠标点击圆圈设置；HDR 仍受系统和硬件限制。

“常驻识别进程”默认开启，已有的关闭偏好会保留。
以低闲置内存为优先时，可在设置中关闭“常驻识别进程”和“模型热启动”，
手动识别时按需加载；重置文字识别设置后需重新检查常驻开关。

兼容处理没有增加后台轮询、常驻兼容进程或截图转换缓冲区。
与其他截图工具的内存和 CPU 对比需要在相同工作负载下测量，不宣称未经验证的节省比例。

## 构建与维护

参见 [构建说明](docs-macos14-personal.md)。工具、依赖、缓存、测试和产物留在仓库内被 Git 忽略的隔离目录，
不修改全局 Rust 默认工具链、Homebrew 或 shell 配置。开发工具不会随应用常驻。

版本采用 `维护版本+up.上游版本`。每次发布递增前面的维护版本，不能只修改不参与 SemVer 排序的 `+up.…`。
发布元数据统一维护版本、上游基线和 macOS 构建号。

上游自动化流程存档在 `.github/upstream-workflows/`，不会向原作者发布渠道推送；当前本机构建、手动发布。

## 子模块

绘图引擎、Qt 画布、更新器和 OCR 各有独立仓库。克隆或切换版本后，在仓库根目录执行下列命令，
使用当前版本锁定的提交。

```sh
git submodule update --init --recursive
```

OCR 子模块保留自己的锁文件和 nightly Rust 工具链，OCR 构建命令需在其目录执行。
参见 [OCR 子模块](snow-crates/crates/simd-paddle-ocr-rs/README.md)。

## 来源与许可证

原作者：**mg-chao**；本分支兼容修改和维护：**trrywui**，2026 年。
原始项目见 [上游仓库](https://github.com/mg-chao/snow-apps/tree/7413717f19dd)。

这是多许可证仓库，范围见 [LICENSE.md](LICENSE.md)：

| 组件 | 许可证 |
| --- | --- |
| `ant_design_qt/` | [Apache License 2.0](ant_design_qt/LICENSE) |
| `snow-crates/` | [GNU GPL v3.0 or later](snow-crates/COPYRIGHT) |
| `snow-draw-engine/` | [Apache License 2.0](snow-draw-engine/LICENSE) |
| `snow_draw_qt/` | [Apache License 2.0](snow_draw_qt/LICENSE) |
| `snow_memory/` | [Apache License 2.0](snow_memory/LICENSE) |
| `snow_rust_ffi/` | [GNU GPL v3.0 or later](snow_rust_ffi/COPYRIGHT) |
| `snow-crates/crates/simd-paddle-ocr-rs/` | [Apache License 2.0](snow-crates/crates/simd-paddle-ocr-rs/LICENSE) |
| `snow_image/` | [GNU GPL v3.0 or later](snow_image/COPYRIGHT) |
| `snow_shot/` | [GNU GPL v3.0 or later](snow_shot/COPYRIGHT) |
| `snow_shot/rust/snow-shot-updater/` | [GNU GPL v3.0 only](snow_shot/rust/snow-shot-updater/LICENSE) |
| 其中的 `crates/snow-diagnostics/` | [GNU GPL v3.0 or later](snow_shot/rust/snow-shot-updater/crates/snow-diagnostics/Cargo.toml) |

第三方材料继续遵循各自许可证，参见 [Snow Shot 第三方声明](snow_shot/THIRD_PARTY_NOTICES.md)
和 [Ant Design Qt 第三方声明](ant_design_qt/THIRD_PARTY_NOTICES.md)。
发布包保留许可证和版权声明，项目源码可从 Release 标签获取。
上游贡献流程参见 [贡献指南](CONTRIBUTING.md)。
