# Windows 外观 v1 本地联调

候选窗使用 nova-ui 的 v2 排版。启用带有 `skin.yaml` 的主题后先出文字，x64 窗口在后台加载安装目录的 `NovaSkinRenderer.dll`。组件按清单校验主题、皮肤和图像，使用 WIC 解码，再按 `NovaUIRegions` 和共享的 `nova_skin_arrange` 生成的指令绘制。组件 ABI 为 4，插件格式仍是 v1。普通主题、Win32 和 GDI 使用基础样式。

切换主题会丢弃旧请求。一个视图最多并发两次解码，等待时只保留最新请求。候选暂时为空时立即清空旧文字和点击区域，保留图片或解码任务最多 750 毫秒，连续空帧不延长时限。按下候选后，图片刷新推迟到松开时。外扩按屏幕可用区域裁剪，DPI 坐标虚拟化时限制在原有内容窗口。

设置页允许先看词块树、列表和向上展开效果。点击应用才更改选择。插件中心校验预览图并提供可选组件补装。缺少组件或图片校验失败时使用基础主题。安装包新装默认不选图片组件，跳过时保留本机离线副本。

## 共享源码与失败回退

CI 与 Release 默认使用 `nova/shared-macos.sha` 中的完整提交号。升级共享外观接口时同步更新该文件，并重新跑三端插件校验与下方复测。手动指定 `macos_ref` 时，打包阶段复用编译时解析出的同一提交。使用 `nova/package.sh` 本地构建时，请将 `NOVA_MACOS_DIR` 指向对应的 macOS 源码与构建产物。

图片解码、组件加载或 COM 初始化失败时，候选文字继续使用基础样式。失败任务不触发重绘，不随每次按键重试。组件补装通知重置渲染器后，同一主题可以重新加载。静默安装烟测检查组件 DLL 和离线副本恰好存在一份。

## 在隔离环境复测

按本仓库的构建流程准备 nova-macos 同版本的 nova-ui，包含 `nova_skin.h` 和 `skin_plan.cc`。在 x64 Native Tools 终端配置 BOOST_ROOT，并完成 Release 版 WeaselUI 和 WeaselIPC 构建。下列示例假设工坊在相邻目录。将工坊的 layered.novaplugin 作为 ZIP 解压到空的临时目录，并将 LAYERED 指向包含 theme.yaml 的那一级。

```bat
set "FIX=..\Nova-skin-studio\tests\fixtures"
call NovaSkinRenderer\build.cmd
call WeaselUI\tests\skin-host.cmd output\NovaSkinRenderer.dll "%FIX%\grid-lamp" "%LAYERED%"
call WeaselUI\tests\panel-mask.cmd output\NovaSkinRenderer.dll "%LAYERED%"
call WeaselDeployer\tests\appearance.cmd "%FIX%\appearance-v1" ".verify\appearance" output\NovaSkinRenderer.dll
```

宿主测试使用真实的线程池、DirectWrite、WIC 与 D2D，替换安装路径查询并控制后台回调时序。隐藏面板测试检查空帧计时器、外扩区域与命中。外观页测试使用临时目录和独立的注册表测试键，测试目标版本设为 1.0.7。传入 DLL 时另查异步预览及上下展开。测试不替换系统输入法。

实机验证仍需要配套的 librime 运行库、实际安装流程以及跨应用和混合 DPI 的前台输入。
