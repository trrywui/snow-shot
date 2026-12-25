# Snow Shot Intel macOS 维护分支

正式名称为 **Snow Shot**，当前源码候选版本为 **1.1.10+up.1.9.6**，Bundle ID 为 `io.github.trrywui.snowshot`。
最低系统为 macOS 14.4，架构为 x86_64。由 trrywui 维护，源自 mg-chao/snow-apps 的 `7413717f19dd`。

## 构建隔离

所有命令在仓库根目录执行。沿用 `.tools/macos14-personal/` 和既有内部构建开关名称，
以复用已验证的工具链和缓存；内部名称不作为应用名称、版本后缀或 Bundle ID。
官方构建配置仍要求 macOS 15，此兼容配置默认不开启。

| 目录 | 用途 |
| --- | --- |
| `host`、`cargo`、`rustup` | 私有工具和 Rust 工具链 |
| `vcpkg`、`installed`、`qt-deps`、`qt` | 原生依赖和静态 Qt |
| `downloads`、`cache` | 源码下载和可复用缓存 |
| `build`、`performance`、`qt-build`、`rust-tests`、`native-tests` | 构建和测试中间文件 |
| `logs` | 构建、验证、性能采样记录 |
| `artifacts/<完整版本号>` | 本次发布的应用、DMG、校验和源码材料 |
| `user-data` | 仅通过开发脚本运行时使用的隔离测试数据 |

环境变量只影响脚本子进程，不修改全局 Rust 默认版本、Homebrew 或 shell 配置。
维护版签名私钥长期保存在登录钥匙串，首次初始化只在当前用户范围内为该证书设置信任，
用途限于代码签名；构建和打包不会自行生成证书或修改信任。
默认并行度为 2，可用 `SNOW_PERSONAL_JOBS=1` 降低负载。
Release 的首次 LTO 链接可能持续数十分钟并使用数 GB 内存，这不是应用运行占用。
ThinLTO 链接缓存位于 `cache/thinlto`，供重复链接复用，不进入安装包。

## 构建和打包

使用现有 Xcode、Python 3、Git 和 rustup，其他工具由脚本准备在隔离目录。
工具链为 Xcode 16.2 / SDK 15.2、Rust 1.97.1、Qt 6.12.0、CMake 4.4.4。
OCR 单独使用子模块锁定的 nightly Rust；通过 rustup 代理选择，工具链仍安装在隔离目录。
Xcode 16.2 的 C++20 线程取消使用其自带实验库选项，不替换全局 Xcode。

```sh
bash scripts/macos14-personal.sh all
bash scripts/macos14-personal.sh package
```

首次构建及同步上游后先执行 `git submodule update --init --recursive`，核对 `git submodule status`。
`snow-draw-engine` 和 `snow_draw_qt` 现在分别提供 Rust 绘图引擎和 Qt 画布，
同时需要 `snow_shot/rust/snow-shot-updater` 和 `snow-crates/crates/simd-paddle-ocr-rs`。
锁定版本见[本次集成记录](reports/upstream-1.9.6-20261225/README.md)。
可单独重试 `bootstrap`、`qt-dependencies`、`qt`、`dependencies`、`configure`、`build`。
`macos14-personal-jpeg` feature 使 TurboJPEG 与静态 Qt 的 JPEG v8 ABI 一致，不应删除。

```text
.tools/macos14-personal/artifacts/1.1.10+up.1.9.6/Snow Shot.app
.tools/macos14-personal/artifacts/1.1.10+up.1.9.6/snow-shot-1.1.10+up.1.9.6-intel.dmg
.tools/macos14-personal/artifacts/1.1.10+up.1.9.6/snow-shot-1.1.10+up.1.9.6-intel.dmg.sha256
```

打包保留 OCR 模型、许可证和第三方声明，并验证签名、Mach-O 系统依赖及最低版本。
不覆盖已有同版本产物；重打包前先移动对应版本目录保存回退材料。

版本唯一配置为 `snow_shot/packaging/macos/maintained-release.json`。
应用和 Git 标签使用完整 SemVer；macOS 数字版本为 `1.1.10`，内部构建号为 `12`。
后续发布递增维护版本及构建号，上游版本需与根构建声明一致。

## 固定签名与覆盖升级权限

从 `1.1.4+up.1.4.3` 起，维护版使用固定证书 `Snow Shot Maintained (trrywui)`。
公开证书指纹和指定要求（designated requirement）记录于
`snow_shot/packaging/macos/maintained-signing.json`，后续版本必须复用。
指纹为 `E2AC5BEA62E3D6643F4DC4ADB155F3BA31D9860E`。
这不等同于 Developer ID 或 Apple 公证；macOS 首次打开和隐私授权仍由系统决定。

```sh
python3 scripts/macos14-signing.py identity
python3 scripts/macos14-signing.py verify --app '/path/to/Snow Shot.app'
```

构建配置使用 `SNOW_MACOS_CODESIGN_IDENTITY=MAINTAINED`，查找固定证书及私钥；
缺失、失效或被替换时立即失败，不自动换证，不退回 ad-hoc。
打包还校验 Bundle ID、公开证书指纹、固定指定要求以及完整嵌套签名。
这些检查仅在构建和打包时运行，不增加应用闲置 CPU 或内存占用。

私钥不在 `.tools/`，`clean --all` 不会删除它。请通过 Keychain Access 找到
`Snow Shot Maintained (trrywui)` 身份，导出含私钥的加密 `.p12` 并离线备份，
密码另行保管。不要把 `.p12`、私钥或密码加入 Git 或 Release。
换机器时先导入同一证书和私钥，并在用户范围内恢复代码签名信任，再执行 `identity`。
仅恢复源码或仅导入公开证书不足以继续签名。

`init` 仅用于本维护分支首次确立身份，已存在策略时会拒绝执行；
首次初始化中断时，`recover` 仅复用已导入的身份完成验证，不创建新证书。
已发布的维护分支不能删除固定策略后重新初始化来解决缺钥问题；须恢复原私钥。

从旧 ad-hoc 包首次切换到固定身份，可能需要在系统设置删除旧的屏幕录制和辅助功能条目，
然后为 `/Applications/Snow Shot.app` 重新授权一次并重启应用。
此后的正常覆盖升级须保持 Bundle ID、安装位置和签名身份，不能混用上游包、旧 ad-hoc 包
或本地另一个签名身份。固定身份改善权限继承，但不保证所有系统版本、策略或签名更换下均免授权。

## 升级与回退

从已发布的 `1.1.9+up.1.6.9` 升级前，正常退出 Snow Shot，备份旧应用及完整数据目录。
维护版默认数据目录为 `~/Library/Application Support/trrywui.snowshot/snowshot/`。
使用自定义目录时，同时备份实际存储目录。配置导出只覆盖设置，回退还需要贴图和历史数据。

1.9.6 的绘图引擎可以读取旧版贴图会话（17）和历史（12）。再次保存时版本分别升至
18 和 13。用新旧引擎对同一组合成数据验证，1.6.9 拒绝两种新格式。
需要回退时先退出新版并单独保留新数据，再配套恢复旧应用与升级前的数据。
升级后新建或编辑的内容如需保留，可先在新版导出图片，导出的图片不包含可撤销的编辑历史。

## 正式运行与开发测试

用户从 GitHub Release 手动下载安装；从旧个人兼容版首次切换时自行处理旧版。
正式维护版之间升级沿用配置和历史，正常退出后替换应用，无需清理数据。
双击应用使用 macOS 标准数据目录，不自动迁移原个人兼容版数据。
构建、清理和打包均不修改 `/Applications` 或已安装应用的数据和权限。
维护者要求手动安装；助手不得为了发布验收替换本机应用。
发行验证区分安装包签名连续性与实际权限继承，后者由维护者手动覆盖升级后验证。
新配置采用上游默认值：登录时启动关闭；现有登录项以系统状态为准。

开发时可隔离运行：

```sh
bash scripts/macos14-personal.sh run --show-main-window
```

该命令在子进程设置 `SNOW_SHOT_PERSONAL_DATA_DIR`，配置、历史、缓存和诊断留在 `user-data`。
开发目录还隔离单实例锁与 IPC 名称，防止开发启动请求被转发给已安装版本。
此变量仅支持绝对路径。显式指定开发目录时忽略可执行文件旁的 `__data_directory`，
防止便携标记指向另一实例正在使用的目录。普通启动不设置此变量，保留原有便携行为。
手动保存和导出由用户选择目录。清理不重置系统隐私权限，也不修改 Snipaste。
开发隔离目录不是正式安装的数据目录。

## 针对性验证

```sh
python3 scripts/test-macos14-personal.py
bash scripts/macos14-personal.sh native-tests
bash scripts/macos14-personal.sh app-tests
```

`native-tests` 检查维护版身份、更新请求隔离和上游更新逻辑。
`app-tests` 只运行设置/数据隔离、图像编码、配置备份恢复、登录项和关于界面相关测试，之后恢复交付配置。
测试不安装应用，不注册真实登录项，不修改已安装应用数据，不运行全量测试。

涉及 Rust API 判断时仅选择相关测试：

```sh
bash scripts/macos14-personal.sh test availability::
bash scripts/macos14-personal.sh test capabilities::
```

翻译使用 `translations` 模式提取，再补齐全部英文、简体中文、繁体中文、俄文目录。
`configure-tests` 只开启测试目标供 `build-target` 按名称构建，不运行全量测试。
`probe` 只验证 Qt / AppKit 初始化，不能代替截图、贴图、快捷键和睡眠恢复等交互验收。
基准测试只使用 `performance` 配置和相关目标。

## 首次截图临时追踪（1.1.6）

按维护者要求，直接在正式维护版加入事件日志，供正常使用数天后定位长时间闲置的首次截图失败。
1.1.6 不改动截图重试、取消、呈现或资源释放策略，不宣称已经修复该问题。
后续根据实际记录定位并修复；仅在维护者再次明确要求时移除本次新增日志逻辑。

新增分类为 `snow_shot.capture_trace`，沿用现有异步日志、大小限制和轮转机制，
不增加后台轮询、截图保活任务或 OCR 常驻。记录的是注册快捷键事件、流程状态、显示几何和错误信息，
不采集普通键盘输入、屏幕像素、窗口标题或 OCR 内容。

事件链包括 `shortcut.native`、`shortcut.dispatched`、`action.received`、
`capture.admitted`、`capture.started`、`capture.qt_layout`、`capture.worker_entered`、
`capture.native_layout`、`capture.native_returned`、`capture.finished`、`capture.presented`。
错误或中断分支使用 `shortcut.ignored`、`action.rejected`、`action.not_dispatched`、
`action.active_session`、`capture.admission_rejected`、`capture.start_ignored`、
`capture.display_changed`、`capture.rejected`、`capture.cancelled` 和 `capture.result_discarded`。
`capture.finished` 在界面过滤过期结果之前保存经过脱敏的原生错误；这样即使旧结果被丢弃，也能看到实际错误。
`capture.presented` 表示显示调用已返回，不单凭该事件断言窗口已在屏幕上可见。

`shortcut.*` 的 `operation` 是注册编号，`action` 是 `GlobalShortcutAction` 枚举，
按现有日志的时间、进程和会话串联到截图入口。`capture.*` 的 `operation` 是截图流程编号；
过期回调的 `request_id` 是实际返回的旧请求编号。
工作流 `status` 为 IdleCold=0、IdlePrepared=1、Capturing=2、OverlayVisible=3、Editing=4、Releasing=5；
工作流 `stage` 为 Inactive=0、Preparing=1、Revealed=2、Live=3。
`application.state_changed` 的 `status` 使用 Qt ApplicationState：Suspended=0、Hidden=1、Inactive=2、Active=4。

显示通知区分屏幕增减、屏幕参数变化和应用隐藏／挂起，随后保存当前屏幕的坐标、尺寸、缩放和刷新率。
原生布局事件中的尺寸是像素，Qt 布局事件中的尺寸是逻辑坐标，避免把两者混为一谈。

正常安装后的日志目录为 `~/Library/Application Support/trrywui.snowshot/snowshot/logs/YYYY-MM-DD/`。
复现时记录第一次失败和第二次成功的大致时间，以及是否刚唤醒、熄屏恢复或切换显示器。
无需先重启应用或清理日志；维护者提供时间后再对照日志修复，不因等待复现而阻止本版正式发布。
助手不替换本机应用，由维护者手动下载安装。

相关回归限于 `snow-shot-capture-workflow-tests`、`snow-shot-diagnostics-tests`、
`snow-shot-global-shortcut-manager-tests`，以及 `python3 scripts/test-macos14-personal.py`。
其中覆盖取消后过期回调的请求编号关联、下一次请求继续派发、错误信息脱敏及内容字段过滤。

## 睡眠后布局缓存（1.1.7）

屏幕配置变化和系统唤醒使 macOS 截图后端的布局缓存失效；下一次截图按需更新缓存，
再固定布局和获取图像。布局更新中或截图期间再次发生变化时拒绝过期结果，
不自动重新启动整次截图。保留 Qt ID、后端 ID、变化计数及刷新耗时的临时诊断，
不增加轮询、截图保活或 OCR 常驻。若 Qt 当前信息仍旧或系统通知没有被观察到，
本次修复不保证恢复；需要真实睡眠场景记录继续验证。

## 上游 1.6.9 集成（1.1.8）

完整合并稳定标签 `v1.6.9_snow-shot`，保留上游历史。截图恢复统一使用上游的
`ScreensDidWake` 通知、GUI / worker 布局版本和截图前按需刷新；移除 1.1.7 的
Rust 外层布局代数、自建系统唤醒监听及对应诊断 FFI。原有后端内部拓扑检查、
固定布局与帧一致性检查、Qt / 后端 ID 与几何匹配及过期请求过滤继续使用上游实现。
不增加截图失败后自动重新启动整次截图的逻辑。

临时追踪继续保留：快捷键和派发、截图入口、Qt / 后端屏幕 ID、匹配失败原因、
布局版本、刷新耗时、后端错误及取消 / 呈现 / 过期结果。布局版本通过 `refresh_id`
记录，不再记录已移除的外层 Rust 代数；后台刷新与截图按版本关联。仍需维护者
明确要求后再集中删除临时追踪，保留应用原有错误日志和崩溃诊断。

保持默认 30 Hz 呈现上限和放大镜装饰缓存。自动贴图 OCR、自动二维码识别、模型
热启动默认关闭；OCR 常驻继续采用上游可配置默认值，用户已关闭的偏好须持久保留。
官方 Sparkle 自动更新不编入维护版，不查询或安装官方包；维护版继续手动更新。
上游新版登录项实现不在启动时自动注册，也不再读写旧初始化标记；现有系统注册
仍由系统状态决定。原有独立 Bundle ID、数据目录、固定签名及 macOS 14.4 下限不变。

自动化回归不模拟真实休眠，也不代替维护者覆盖安装、权限继承及长期闲置试用。
实际验证结果见 `reports/upstream-1.6.9-20261130/README.md`。

## 截图前活动屏幕校验（1.1.9）

12 月 3 / 4 日的日志证明，唤醒时刷新成功后，首次截图仍可能复用与 Qt 不一致的后端 ID。
worker 现在在初始布局发布和像素获取前，通过 CoreGraphics 读取当前活动屏幕 ID，
按集合核对缓存。ID 一致则复用；不一致时额外刷新一次并重新核对，再继续同一截图请求。
查询失败、刷新失败或更新后仍不一致则保留错误并拒绝布局，不绕过原有 Qt / 帧匹配检查。

仅在截图触发时增加元数据校验，不增加后台任务、整次截图重试或持久状态。
继续保留临时日志，新增 `capture.system_layout`、`capture.layout_invalidated`，
按需刷新来源为 `active_display_refresh`。低占用设置和固定签名策略不变。
已核对上游 1.7.4 / `931bf192b`，未发现对应处理，本次不完整合并该版本。
回归与验收见 `reports/capture-layout-20261204/README.md`。

## 上游 1.9.6 集成（1.1.10 候选）

沿用上游窗口准备、已显示窗口释放和多贴图关闭逻辑。保留上节所述的首次截图即时校验与临时日志，
在新的错误类型中保留后端详情。默认双击贴图切换缩略模式，已保存的鼠标动作优先。
截图首次外拖采样与后续帧共用 30 Hz 上限，放大镜只保留一份装饰缓存。
详见[集成与验证记录](reports/upstream-1.9.6-20261225/README.md)。

## 内存和 CPU 采样

```sh
# 将 12345 换成实际 PID，可追加辅助进程 PID。
bash scripts/macos14-personal.sh measure 60 12345   > .tools/macos14-personal/logs/snow-idle.csv
```

每秒读取 physical footprint、resident memory、CPU 时间差和唤醒计数，不操作进程，不链接进应用。
CPU 100% 表示占满一个核心，计算均值时排除每个进程第一条记录。
进程退出或 PID 复用时直接报错；工具不会自动发现新辅助进程，也可能漏掉短暂峰值。
Resident memory 包含共享页，不能简单相加作为独占内存。
比较时对齐截图内容、像素尺寸、贴图数量、自动识别、历史策略和等待时间。
目前没有完成与 Snipaste 的公平性能对比，不宣称固定节省比例。

## 清理和发布

```sh
# 清理中间文件，保留工具、缓存、日志、产物和测试数据。
bash scripts/macos14-personal.sh clean
# 显式删除整个隔离目录，包括工具、缓存、产物和测试数据。
bash scripts/macos14-personal.sh clean --all
```

清理需要专用标记，拒绝危险符号链接；先退出使用这些目录的测试进程。
源码、Git 分支、已安装应用及其标准目录数据不会被删除。发布后不自动清理缓存。

本机构建并手动发布 GitHub Release，附件仅提供 DMG 和 SHA256。
本项目源码以发布标签的 Git 源码包提供；不向 Release 上传依赖源码包或签名密钥。
如需在本地收集依赖源码，可使用 `bash scripts/macos14-personal.sh sources`，
按实际依赖库存中的校验和验证；同版本源码包已存在时拒绝覆盖。
上游发布流程位于 `.github/upstream-workflows/`，不会自动执行。
同步上游后重新检查 API 判断、JPEG ABI、依赖最低版本、Bundle ID、更新策略及相关功能。
