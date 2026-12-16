# Wyrm 迁移记录（`../wyrm` `2f53431`）

- **AudioStream 缺少每流混音控制。** API 仅提供 `write`、`play`、`pause`、`isPlaying`、`setPosition`；`AudioStream::setPosition` 会启用空间化，且没有每流增益/声像/距离或关闭、查询空间化状态的接口。影响：不能原生实现每源直通和增益；定位立体声流会重复空间化。绕行：Bitling 保留每源单声道 DSP/混音并输出到未定位的立体声流。

- **headless 音频没有最终 PCM 读回。** 公开 API 无法捕获引擎混音后的波形；Bitling 的离线混音波形断言仍覆盖 DSP。`testWyrmHeadlessOutputAndPartialWrites` 用显式 headless `AudioDevice` 检查部分写入暂停/恢复和 stop→restart 丢弃旧样本（`underrunSamples == 2`）。`testSizzlePlaysWhileGuestClockIsFrozen` 验证 400 帧 guest 间隔后 probe 为 800 underruns，零增量更新将本地 SFX 推进至 2400，后续冻结轮询仍为 2400。最新版无告警构建且 `ctest -R '^workbench_audio$'` 通过（`DISPLAY`/`WAYLAND_DISPLAY` 未设置）；不读回最终 PCM、不用真实音频硬件。

- **纹理 min/mag/mip 采样模式不可分设。** `TextureOptions.filter` 同时决定 sampler 的 min/mag/mip 过滤，`generateMipmaps` 则独立控制 mip 生成。1600×900 六机视角中，320×240 终端缩至约 198×142；同机位、同客机、同材质下，Nearest/ClampToEdge 且不生成 mip 时细笔画断裂（`build/atlas-view/no-mips/desk.png`），生成 mip 后恢复许多。绕行：`src/workbench/scene.cpp` 为 RGB565 动态面板启用 mip、OLED 关闭；最终图见 `build/atlas-view/after/{desk,terminal,radio}.png`。AMD 离屏及 Xvfb/lavapipe 六客机旋转、更新、边缘测试通过。仍不能组合缩小时 Linear、放大时 Nearest。

- **ImGui Overlay 不能选择 TTC 字体 face。** `wyrm::imgui::Overlay` 用户字体接口只有路径和像素高度；`wyrm::render2d::Font::load` 则支持 collection index。`main` 将 `toolbar.chineseFontPath()` 传给 Overlay，但不传 face index；Toolbar 选择 Noto TTC face 2 时，Overlay 可能落到默认 face、显示日文字形的汉字变体。此影响尚未复现。

- **`ui::Context::textField` 仅以 `Key::Enter` 提交。** `editInput.enter` 只读取 `Key::Enter`，而 `Key::KeypadEnter` 独立暴露；实际遇到聚焦的有效频道名无法用小键盘 Enter 提交。Bitling 在频道字段额外处理无修饰键的 `KeypadEnter`，沿用 IME 组合抑制；文本输入区域随字段关闭清除。

- **并行 Wyrm 编辑期间的一次构建阻断（暂态观察，非目标修订缺陷）。** Wyrm 工作树基于 `94d2415` 的未提交 Windows 字体路径重构将 `nativePath` 改为 `displayPath`，HarfBuzz 错误路径漏改变量名，阻断共享 `build/migrate`。改用 `git archive 2f53431` 的 `build/wyrm-2f53431` 并以 `-DBITLING_WYRM_DIR` 指向干净副本后，UI/input/audio/scene targets 编译且定向测试通过；未修改 Wyrm。

- **LightweightVK 同步验证设置已弃用。** AMD 无窗口六机运行 `tests/workbench.cpp` 的 `checkReadback`（`enableValidationSync = true`）时，`build/atlas-view/after.log` 每次 `vkCreateInstance()` 都提示 `syncval_submit_time_validation` 应改为 `syncval_full_validation`；Wyrm 绑定的 LightweightVK 仍传旧项。没有 VUID 或 `SYNC-HAZARD`。保留同步验证、不屏蔽告警；需要依赖更新设置名才能消除告警。
