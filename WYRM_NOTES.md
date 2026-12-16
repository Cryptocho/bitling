# Wyrm 集成记录

目标依赖：`../wyrm`，提交 `6a9f86329434607f677e90f3b32de793ebd4aad3`（2026-12-16）。本文件只记录实际核验到的集成摩擦或缺陷；API 能力缺口不等同于 Wyrm 缺陷，未复现的性能/画面问题标为待测，不作结论。每项保留证据、触发方式、影响、当前绕行方式与建议改动。

## 已核验的集成摩擦

### 图像纹理更新与像素采样
- **证据 / 触发：** `include/wyrm/render3d.hpp` 的 `Renderer` 仅公开 `createTexture(ImageData)` / 路径重载与 `createMaterial(MaterialDesc)`；没有原位更新或纹理过滤参数。`src/render3d/renderer.cpp:232-241` 固定使用 Linear min/mag/mipmap、Repeat 寻址及 4× anisotropy。View 的隔离画面 `build/view/native-crop.png` 显示原生 OLED 近摄边缘偏软；`build/view/wrapped.png` 显示左侧亮列图案在最右黑列出现约 5 px 幽灵线，View 报告该条件下边缘回卷。
- **影响：** 调用方不能更新既有纹理，也不能为像素屏指定 nearest/clamp。改变画面需重建纹理及引用它的材质；`src/render3d/resources.cpp:273-284` 每次创建时为整条 mip 链创建纹理并从初始数据生成 mipmaps。
- **绕行：** `src/workbench/scene.cpp:57-82` 已实现 CPU 4×整数倍展开、像素间暗缝和外沿暗 texel；View 报告加暗边后边缘幽灵线消失（`build/view/guarded-edge.png`）。View 的动态隔离样例在内容变化时重建纹理与材质（非 Wyrm 原位更新）。预分配像素缓冲后，样例中 OLED 每帧改 1 bit 时 `View.update` 均值 0.70 ms（基准条件见下）。
- **建议：** 增加纹理像素更新 API 和可配置 nearest/linear 过滤及 clamp/repeat 寻址；实现时明确 mip 更新语义。

### 动态几何与重复小部件
- **证据 / 触发：** `render3d.hpp` 只公开 `Renderer::createMesh(const MeshData&)`，无更新/实例化接口；`src/render3d/resources.cpp` 为每次 `createMesh` 新建顶点与索引 GPU buffer，`src/render3d/renderer.cpp` 的 `drawItems` 对每个 draw item 发出一次 `cmdDrawIndexed`。移动导线需要替换网格；大量焊点、针脚等重复物件会形成多个 draw item。
- **影响 / 测量：** View 隔离样例使用 AMD 设备、clang++ `-O1` + Wyrm Debug、1920×1080 offscreen、2 帧在途、validation 关闭；每组 5 帧预热、48 帧，组末调用一次 `pixels()`。预分配 OLED 缓冲后的各组 `View.update/总耗时` 均值（ms）依次为：103 个 SceneObject/14 个 GLB 套件/3 条线静止 `0.008/3.47`；OLED 每帧改 1 bit `0.70/3.47`；移动 A 板并重建 3 条线 `1.30/3.67`；再加 560 个焊点、共 663 个对象 `1.30/5.89`。此外在 1080p 双缓冲、每帧 OLED 改 1 bit、36 条铜迹 + 72 焊点（211 个对象）的 24 帧组中，每帧移动 A 板并重建 36 条迹线为 `View.update/总耗时 = 4.91/7.18 ms`；改为复用单位截面铜迹网格、只变换姿态和长度后为 `1.20/4.40 ms`。总时间含并行 GPU 与抖动，测试不含 sim/UI；均为 Debug 隔离样例，不是性能回归结论，也不能单独归因 Wyrm。
- **最新 M1 实测（固定 m0_loom，开发中快照）：** View 使用 M0 `dce3f05` 与 Desk+两个真实 ELF 跑 450 quanta 后的第 9 帧；3 wires、79 铜迹、90 焊点。1920×1080、双缓冲、validation 关闭，每模式静态测 32 帧。On：281 对象、4.82 ms/帧；XRay：281 对象、4.83 ms/帧；Off：272 对象、4.82 ms/帧；新增一段真实 solder 后翻板：282 对象、4.62–5.77 ms/帧。该快照替代先前随布线变化的数据；不含 UI/模拟。View 报告 `build/view/loom-test6.log` 的 1600×900 Test 6 显示逐位匹配 374/374，像素区计数 OLED 3888、LED 1511、半透明 165094；未见 Vulkan validation 错误（仅已有同步验证 warning）。
- **绕行：** 重复静态形状共享 `MeshHandle`、只改变 `SceneObject::transform` 已在 `src/workbench/scene.cpp:194,220-228` 实现；三根可弯导线仍在端点变化时重建网格（`scene.cpp:230-235`）。上述测量是隔离样例，非稳定帧时间保证。
- **建议：** 保留该样例作为后续对照；仅当可重复测得瓶颈后再考虑实例绘制或可变网格更新 API。

### IBL 首次生成及光照变化会同步阻塞渲染帧
- **证据 / 触发：** `Renderer::renderFrame(scene)` 在 IBL 开启时调用 `ensureEnvironment`（`src/render3d/renderer.cpp:956`）；`environmentHash` 对 sky zenith/horizon 颜色、方向光方向/颜色/强度的 float 位模式计算哈希（468-482），哈希变化时同步执行 `detail::ibl::bake` 与 GPU upload（485-499）。View 在 Wyrm Debug、1920×1080/103 对象、每次 `renderFrame()+pixels()` 的隔离测试中测得：关闭 IBL 首帧约 51 ms；开启 IBL 首帧约 6286 ms；同环境下一帧约 35 ms；方向光 `intensity += 0.001` 再耗约 6284 ms；随后约 35 ms。
- **影响：** 首帧或环境参数变化可阻塞数秒；若工作台把此帧耗时直接作为模拟 delta，会把模拟/输入推进数秒。数据仅为 Debug 隔离测量，不外推 Release 性能。
- **绕行：** 固定 sky/方向光环境，动态效果改用 point light 或 emissive；应用在首次渲染期间暂停模拟计时，并限制恢复后的单帧 delta，不以改写模拟状态掩盖卡顿。
- **建议：** 评估预烘焙/缓存或异步预热；在没有可复现需求前不扩充高维护成本的配置面。

### 不支持按 SceneObject 关闭阴影投射
- **证据 / 触发：** `include/wyrm/render3d.hpp` 的 `SceneObject` 没有 shadow-caster 开关；`src/render3d/renderer.cpp:769` 的 shadow pass 对所有不透明 draw item 调用 `drawItems`（`includeBlend=false, includeOpaque=true`），透明 shell 不进入该 pass。Assets/View 在 `build/view/xray.png` 观察到 shell 透明显示时，HOLD/RUN/IN 印字仍把阴影投到桌面。
- **影响：** 彩色印字可见但其投影显得悬浮/违和；单靠当前 per-object API 不能去掉印字的投影。
- **绕行：** View 已将 X-ray 下所有 case 节点切换为 Blend 材质：shell 用青色玻璃，trim 用半透明深色玻璃（`src/workbench/scene.cpp:188-190,252-253`）。更新后的 `build/view/xray.png` 不再显示原先的悬空字影；以透明 trim 替代不透明印字会降低文字/部件对比度。
- **建议：** 为可分离的 draw item 提供默认开启的 `SceneObject::castShadow` 控制，并在 shadow pass 按标记过滤。

### 实时空间化程序音频
- **证据 / 触发：** `include/wyrm/audio.hpp` 提供 `AudioDevice::setListener`、带空间位置和距离参数的 `SoundParams`，并以 `play(const Sound&, SoundParams)` 播放；`Sound`/`Music` 从文件路径加载。`src/audio/audio.cpp` 在启动 voice 时设置位置；公开 API 没有 PCM 输入流，也没有对已播放 voice 更新位置的方法。持续合成的蜂鸣器/扬声器或移动音源会遇到此限制。
- **影响：** 当前 API 可做文件音效的空间播放，但不能直接把实时模拟 PCM 送入 Wyrm，也不能持续移动既有音源；尚无实际工作台音频故障记录。
- **绕行 / 离线验证：** Audio 的 `tests/audio.cpp` 以单独 `find_path` 得到的 miniaudio 头文件构建，链接 Wyrm 已编译的 `wyrm::audio` 后端，未重复定义实现；无设备离线功能测试通过（声道翻转、距离衰减、多音源混合、Direct Monitor、电压换算、欠载/过载处理）。这不验证真实设备播放。
- **状态：** Bitling 的 PCM mixer 与离线测试已实现，但尚未接入应用/真实音频设备；实时播放与空间化仍待 M2 验证。Wyrm 原生 `AudioStream` 和播放中移动 voice API 仍缺。
- **建议：** 如工作台实测确认需要，增加由 PCM ring buffer 或回调供给的 `AudioStream`，并支持播放中更新空间参数。

### glTF 材质名在解析结果中的缺失
- **证据 / 触发：** `include/wyrm/assets.hpp` 的 `MaterialData` 无名称字段；`src/assets/glb.cpp` 从 glTF 材质填充该结构时只读因子、贴图等属性。Assets 在 scope_case 上遇到多 primitive 共用节点、材质不同的情况，需要按原材质名区分 X-ray 部件。
- **影响：** 想对部分材质做 X-ray 不能按材质名选择性替换；需把目标材质拆到独立节点，或对整个节点统一处理。
- **绕行：** Assets 将 `led_0`、`display_0` 等需单独控制的部件拆为有专名的节点；scope_case 需整体处理或在资产中拆分节点。
- **建议：** 在 `assets::MaterialData` 中保留 glTF 材质名，并由 `uploadModel` 的绑定数据提供可按材质名检索/替换的依据。

### GLB 材质不支持 transmission / IOR 透射折射
- **证据 / 触发：** `assets::loadGlb`（`src/assets/glb.cpp:1304-1337`）只接受 required `KHR_materials_emissive_strength`，其它 required extension 会报 unsupported；`MaterialData`/`MaterialDesc` 也没有 transmission 或 IOR 字段。Assets 在 M2 Blender 掌机外壳材质上遇到透射/折射需求。
- **影响：** 当 GLB 将 `KHR_materials_transmission` / `KHR_materials_ior` 声明为必需扩展时，Wyrm 会拒绝载入；仅用 alpha blending 无法表达具有厚度的真实透射/折射。
- **绕行：** 当前掌机外壳以 baseColor alpha + `AlphaMode::Blend` 模拟半透明糖果塑料；可视化是近似效果，不是厚度折射。
- **建议：** 若产品资产确需真实透射，再为 glTF importer、材质数据和 render3d 材质/着色路径增加对应扩展支持；不需要时避免让 Blender 输出不支持的 required extension。

### GLB Empty 锚点查询需同时保留 ModelData
- **证据 / 触发：** `include/wyrm/assets.hpp` 的 `ModelData::nodes` 保留各节点名称，`render3d::SkeletonNode` 只保留 rest transform/parent、不保留名称。`uploadModel`（`src/assets/glb.cpp:1343-1452`）只为有 primitive 的节点生成 `UploadedModel::objects` 与 `bindings`；`UploadedModel` 虽保留骨架与动画，但 Empty 节点没有对应对象。View 在查询 `cable_out`、`board_mount` Empty 锚点时遇到此情况。
- **影响：** 调用方需在销毁 `ModelData` 前按同一节点索引查名称，并自行计算 rest-pose 世界矩阵，无法只从 `UploadedModel` 按名称获得 Empty 锚点。
- **绕行：** 保留 `ModelData`，在 `ModelData::nodes` 中按名查索引，再用 `render3d::sampleAnimation(model.skeleton, {}, 0.0f).nodeWorldMatrices[index]` 取得 rest pose 矩阵；`uploadModel` 内部也以空 `AnimationClip` 采样 rest pose。
- **建议：** 提供 rest-pose 查询 helper，或在上传模型结果中保留有名节点索引/锚点数据；避免消费者为静态模型伪造空动画 clip。

### 图形验证错误缺少程序化测试钩子
- **证据 / 触发：** `include/wyrm/graphics/device.hpp` 的 `DeviceConfig` 可设置 `enableValidation`，但 `Device` 没有验证消息回调/计数读取 API；`src/graphics/device.cpp:247-259` 开启验证层并将 `terminateOnValidationError` 设为开启验证时即启用。View 的图形烟测需发现 Vulkan validation 错误。
- **影响：** 测试不能直接从 Device 读取或断言验证消息；测试运行器需依赖进程退出/标准错误，而非明确的 Wyrm 诊断接口。
- **绕行：** 已在 `src/workbench/CMakeLists.txt:74` 配置 CTest `FAIL_REGULAR_EXPRESSION "Validation Error|VUID-|SYNC-HAZARD"`；保留 validation/synchronization validation，同时不因已知的 `VALIDATION-SETTINGS` 弃用 warning 误失败。
- **建议：** 暴露可供测试断言的验证错误回调或错误计数，并保留诊断文本；需避免并发回调访问带来的数据竞争。

### ImGui Overlay 不支持中文字体字形
- **证据 / 触发：** `include/wyrm/imgui.hpp:48-50` 说明 `Overlay::text` 接收 UTF-8，但内置 bitmap font 对 Latin 字符以外使用 fallback；`src/imgui/imgui.cpp:235-255` 只添加、烘焙并锁定内置 bitmap font 的默认 glyph ranges。Inspector 窗口显示中文标签时会触发 fallback。
- **影响：** 中文文本虽可传入 API，但不能以中文字形正常显示；Bitling 的中文 inspector/debug UI 无法直接使用该 Overlay 显示可读中文。
- **绕行：** Wyrm 另有 `render2d::Font::load(device, path, pixelHeight)`（`include/wyrm/render2d/font.hpp`，FreeType + HarfBuzz UTF-8 shaping）和接收 `Font&` 的 `ui::Context`（`include/wyrm/ui.hpp`）；可用该 UI 路径显示中文，或在 ImGui Overlay 中暂用 Latin/ASCII。`Overlay` 不能接入此 `Font`。
- **建议：** 优先用已有 `render2d::Font` + `ui::Context` 绕行；若工作台确需 ImGui Overlay 中文，再评估为 Overlay 增加可选字体/字形范围支持，而非扩大默认 atlas。

### render2d::Font / ui::Context 不提供字体回退链或 TTC face 选择
- **证据 / 触发：** `Font::load(device, path, pixelHeight)` 只接收路径与字号；`src/render2d/font.cpp:187` 固定调用 `FT_New_Face(..., 0, ...)`，`hasGlyph`（494-501）只查当前 face。`ui::Context` 只接收一个 `Font&`（`include/wyrm/ui.hpp:109`）。Toolbar 用 NotoSans-Regular.ttf 显示外部中文名称/通知时观察到方框（`build/toolbar/en-400-rails.png`）；改用 NotoSansCJK-Medium.ttc 后中文正常（`build/toolbar/zh-narrow.png`）。
- **影响：** 选择不含 CJK 的 Latin 字体时，UI 缺字不能自动从另一字体补齐；对于 TTC 也不能指定非 0 的 face index。`hasGlyph` 可查询缺字，但不执行回退。
- **绕行：** Toolbar 计划优先选覆盖 CJK 的字体，并用 `hasGlyph` 将仍缺字的文本交给辅助字体/`SpriteBatch::drawText`；这是应用侧方案，尚未记为已集成。
- **建议：** 当前已验证的 CJK 字体足够时由应用选定该字体；若未来需要任意用户字体混排，再考虑 UI 字体回退链及明确的 TTC face 选择 API。

### ImGui Overlay 不提供输入捕获状态或窗口范围
- **证据 / 触发：** `include/wyrm/imgui.hpp` 的 `processInput(const InputState&)` 把输入送入 Overlay，但没有消费输入、`WantCaptureMouse/Keyboard` 查询或窗口范围查询 API。Bitling 的 `WorkbenchInput` 根据同一 `InputState::mousePressed` 拾取板子（`src/workbench/interaction.cpp:328`）；不告知 UI 捕获状态时，同一按键可能同时激活 UI 和世界拾取。
- **影响：** ImGui 窗口可移动，固定屏幕区域不能持续代表实际 UI 命中区；可能发生 UI 点击穿透到板子操作。
- **绕行：** M1 通过 `WorkbenchInput::setUiPointerCaptured` 保留左上固定 UI 区域来屏蔽拾取（`src/workbench/interaction.hpp`）；其余控制走键盘，Overlay 按钮操作在下一帧应用。
- **建议：** 提供 UI 输入捕获状态；若使用者需手动划分区域，再提供可查询窗口范围，避免每个客户端重复实现固定 hit box。

### 同步验证触发 LightweightVK 弃用警告
- **证据 / 触发：** View 在隔离链接 Wyrm、Vulkan SDK 1.4.363 环境中，以 `graphics::Device({.extent={1280,720}, .enableValidation=true, .enableValidationSync=true})` 创建空场景，`vkCreateInstance` 即输出 `VALIDATION-SETTINGS` warning：`syncval_submit_time_validation is deprecated, please use syncval_full_validation`。Assets 在 M2 独立离屏验证渲染中也记录到同一 warning（`build/art/render.log`，MessageID `0x7f1922d7`），未阻止三态出图。`cmake/WyrmPinnedSources.cmake:54-57` 固定 LightweightVK 1.4.14；`src/graphics/device.cpp:247-259` 将 `enableValidationSync` 传入后端配置。
- **影响：** 验证测试即使没有场景绘制也会有弃用 warning；将所有 warning 当失败会造成误报。View 的验证测试应区分警告与 `Error`/`VUID`。
- **绕行：** 测试保留 validation 与 synchronization validation，只将 CTest 失败匹配限制为 Vulkan 错误/`VUID`，不匹配所有 warning。
- **建议：** 后续更新 LightweightVK/同步验证配置时改用 `syncval_full_validation`；更新前按错误级别/`VUID` 过滤测试输出。

### miniaudio 头文件路径未通过 `wyrm::audio` 传递
- **证据 / 触发：** `cmake/Audio.cmake:5-22` 用 `find_path(WYRM_MINIAUDIO_INCLUDE_DIR ...)` 查找 miniaudio，并把头文件目录设为 `wyrm_audio` 的 `SYSTEM PRIVATE` include；实现宏位于 `src/audio/miniaudio_backend.c`。Audio 在 Bitling 自写临时 mixer 时需要从消费者源码 `#include <miniaudio.h>`，但仅链接 `wyrm::audio` 不会继承该 include 路径。
- **影响：** 过渡 mixer 无法仅靠 Wyrm target 头文件依赖编译；若另外编译 miniaudio 实现，还会与 Wyrm 后端重复定义/实现。
- **绕行：** `tests/audio.cpp` 编译时单独定位并添加 `miniaudio.h` include 路径，再链接 Wyrm 编译进 `wyrm_audio` 的实现且不定义 `MINIAUDIO_IMPLEMENTATION`；无设备离线功能测试通过、未重复定义实现。此路径未由 `wyrm::audio` target 传递，且不代表真实设备播放已验证。
- **建议：** 优先提供 Wyrm `AudioStream` 等公开 API，避免消费者直接依赖内部 miniaudio 头文件；若确定要支持这种直接集成，再由 Wyrm 明确导出稳定的头文件依赖。

## 已应用并完成离屏烟测的宏观视图

### M1 相机、尺度与阴影范围
- **证据 / 触发：** Bitling 视图相机已覆盖 Wyrm 默认值：`src/workbench/workbench.hpp` 使用 32° FOV、near `.02`、far `12`，默认距离 `1.56`；`src/workbench/scene.cpp:206-209` 使用 shadow extent `1.05`、near `.01`、far `3.5`、map size `2048`、AO radius `.085`；交互主程序将 AO radius/intensity 改为 `.055/.8`（`src/workbench/main.cpp:262-263`）。View 的最新 1600×900 offscreen Test 6 图 `build/view/loom-test6.png` 展示两板与 scope 完整入镜；`loom-test6.log` 报 `bits=374/374 trace=3888 LED=1511 translucent=165094`，无 Vulkan validation 错误（仅已有同步验证 warning）。
- **影响 / 结论：** 当前宏观总览未观察到近裁剪；此图确认该视角可绘制，不是 close-up 最小缩放、AO 接触质量或 shadow acne 的量化测试。Wyrm 默认 near `0.1f` / shadow extent `14.0f` 已由 Bitling 显式覆盖，并未成为已复现问题。
- **绕行：** 无需绕行；工作台相机、阴影及 AO radius 已采用适配场景尺度的设置。
- **建议：** 保留当前已验证总览参数；仅在近距离 soldering 视图出现可复现裁切/阴影问题后再调整。

## 尚未确认的微小接触阴影细节

### AO depth bias 与 shadow receiver bias 未开放配置
- **证据 / 触发：** `src/render3d/renderer.cpp:58,656` 将固定 `kAoDepthBias = 0.015f` 写入 AO 参数，`shaders/render3d/ao.slang:42,73` 用它计算接触朝向；`RenderSettings` 没有 AO bias 设置。Bitling 按 `1 unit = 10 cm` 建模；View 报告的 `0.012` 高焊点低于固定 bias。`shaders/render3d/shadow.slang:49-52` 也固定使用 `0.00012 + 0.00075 * (1 - ndotl)` receiver bias。
- **影响 / 状态：** shader 公式表明低于 AO bias 的法线方向位移会被压为零朝向贡献；但最新 offscreen 图并未单独隔离验证该焊点的 AO 影响，故仍是源码推导的潜在尺度问题，不记作已复现画面缺陷。当前没有可调 AO/shadow bias 的公开参数。
- **绕行：** `RenderSettings::ao = false` 可整体关闭 AO，但会失去所有 AO 效果；没有局部调节 bias 的绕行。
- **建议：** 暂不要求上游改动；若特写实测出现接触遮蔽缺失或 acne/漏影，再以明确单位语义评估 bias 参数。

## 环境验证限制（非 Wyrm 缺陷）

### Xvfb 下需显式选择可呈现的 Vulkan ICD
- **证据 / 触发：** Bench 在隔离 Xvfb `:97`（1440×900×24、`WAYLAND_DISPLAY` 未设置）以默认 Vulkan ICD 启动 Wyrm `platform::Desktop`，MESA 输出 `vulkan: No DRI3 support detected - required for presentation`，随后报 `The selected graphics queue cannot present to this GLFW surface.`；改用 `DISPLAY=:97`、`unset WAYLAND_DISPLAY`、`VK_DRIVER_FILES=/usr/share/vulkan/icd.d/lvp_icd.x86_64.json` 后 GLFW 窗口已创建并可见。
- **影响：** 默认 ICD 配置下 Xvfb 不能呈现窗口；这是测试环境 ICD/WSI 配置问题，不是未解决的 Wyrm 故障。
- **绕行：** Xvfb 测试显式设置 `VK_DRIVER_FILES` 指向 Lavapipe；无窗口场景仍可用 Wyrm headless/offscreen `graphics::Device` 保存 PNG。
- **建议：** 在隔离测试启动脚本配置 ICD；将 offscreen 图形测试与 Xvfb/真实 WSI 呈现测试区分。
