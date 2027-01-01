# HOI4 Vector Font (`v1.0.0`)

为《钢铁雄心 IV》**v1.20.x (DX11)** 打造的高清系统矢量字体与 UI 贴图锐化插件，基于 **C++20 / DirectWrite / DX11 / MinHook / Dear ImGui**。支持 **2K / 高分屏 / 非 100% UI 缩放**，并兼容原版及 **KR / KX / TNO / TFR / OWB / CWIC** 等大型 Mod。

> 本仓库为纯净画质版（矢量字体引擎 + UI 贴图锐化 + F9 实时设置面板），不包含任何游戏逻辑或帧率调度修改。

## 核心特性

### 矢量字体引擎 (`DirectWrite + DX11`)
- **Native-DPI 1:1 物理像素光栅化**：按屏幕真实物理像素（如 1.2x / 1.3x UI 缩放）直接光栅化并逐字对齐物理像素网格，彻底解决 UI 缩放发糊问题。
- **均衡双源 RGB / BGR ClearType**：支持 DX11 双源混合真 RGB/BGR 次像素抗锯齿，同时提供灰度抗锯齿与 2x RGSS 超采样柔和模式，适配 IPS/VA/OLED 面板。
- **悬停提示 / 国策预览离屏 RT 高清化**：离屏渲染目标同样按物理分辨率创建并 1:1 像素对齐贴回，告别模糊预览框。
- **顶部栏防换行与紧凑排版**：自动收紧矢量字字距以贴合原版 `.fnt` 宽度，并放宽顶部栏单行数值框（人力 / 政治点 / 经验 / 日期等）的换行限制。
- **地图国名 2x 高清多页图集**：`tahoma_60` 支持 2x 高清光栅化（多页 4096×4096 按需扩展）+ Mipmap + 16x 各向异性过滤，支持深色描亮边（原版/KR）与浅色描黑边（TNO/暗色图）实时切换。
- **大型 Mod 零破坏兼容**：追加独立矢量贴图页，完整保留 Mod 内置图标字体（如 `kr_texture_font`、私用区符号）。

### UI 贴图锐化 (`Bicubic + AMD CAS`)
- 对缩放后发糊的 2D UI 贴图（国旗 / 按钮 / 图标 / 将领肖像 / 边框）应用 **5-Tap Catmull-Rom 双三次重采样 + AMD CAS 对比度自适应锐化**。
- 可独立开关，并可实时调节锐化强度，不影响地图与已对齐的矢量文字。

### 内置实时选字面板 (`F9`)
- **分类独立设置**：正文 (`Body`)、标题 (`Heading`)、地图大字 (`Map`)、打字机 (`Typewriter`) 分别可选字体、字重、字号倍率、描边、字间距、基线偏移。
- **一键预设**：内置 `原版/KR`、`TNO 终端`、`经典宋体`。
- **自定义字体热重载**：将 `.ttf/.otf/.ttc` 放入 `plugins\hoi4_vector_font\fonts\`，在面板左下角点击「刷新字体」即可选用。
- **诊断与状态页**：实时显示分辨率/缩放倍率、图集占用、ClearType/RT 计数与 Hook 状态。
- **可配置热键**：支持 `F8` / `F9` / `F10` / `F11` / `Insert` / `Home`。

### 零侵入加载
- 采用 `xinput1_3.dll` 精确序号转发代理，**不修改 `hoi4.exe`**、不影响成就/校验码。

## 安装与卸载

- **安装**：将编译产物 `xinput1_3.dll` 复制到《钢铁雄心 IV》根目录（与 `hoi4.exe` 同级）。启动游戏后会自动生成：
  - `plugins\hoi4_vector_font\config.ini`（UTF-8 配置文件）
  - `plugins\hoi4_vector_font\fonts\`（自定义字体目录）
  - `plugins\hoi4_vector_font\hoi4_vector_font.log`（运行日志）
- **卸载**：删除游戏根目录的 `xinput1_3.dll`（可选删除 `plugins\hoi4_vector_font\` 文件夹）。

也可使用仓库根目录的部署脚本（自动查找 Steam 安装路径，或手动指定 `-GameDir`）：

```powershell
.\deploy.ps1
# 或手动指定路径
.\deploy.ps1 -GameDir "C:\Path\To\Hearts of Iron IV"
# 卸载
.\deploy.ps1 -Uninstall
```

## 从源码编译

### 环境要求
- Windows 10/11 x64
- Visual Studio Build Tools（含 MSVC x64 工具链与 Windows SDK `10.0.26100+`）
- CMake `3.24+` 与 Ninja
- 构建时通过 CMake `FetchContent` 自动拉取 MinHook 与 Dear ImGui（也可通过 `-DFETCHCONTENT_SOURCE_DIR_*` 指向本地源码）

### 编译命令
在 **Developer Command Prompt / x64 Native Tools Command Prompt**（或先调用 Visual Studio 的 `vcvars64.bat`）中运行：

```bat
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
```

默认使用静态 CRT (`/MT`) 编译，生成的 `build\xinput1_3.dll` 无外部 `VCRUNTIME` 依赖。

## 目录结构

```text
├── CMakeLists.txt
├── deploy.ps1
├── LICENSE
├── README.md
└── src/
    ├── dllmain.cpp              # 代理入口与模块初始化/卸载
    ├── core/                    # 路径、日志、UTF-8 配置、RTTI/AOB 扫描
    ├── fonts/                   # DirectWrite 枚举与光栅化、DX11 动态图集、字体引擎 Hook
    ├── hooks/
    │   ├── dx11_imgui.*         # DX11 Present/ResizeBuffers Hook 与 F9 设置面板
    │   └── ui_upscaler.*        # UI 贴图 Bicubic + AMD CAS 锐化管线
    └── proxy/                   # xinput1_3.dll 11 序号转发代理
```

## 致谢与许可

- [MinHook](https://github.com/TsudaKageyu/minhook) — API Hook 库
- [Dear ImGui](https://github.com/ocornut/imgui) — 内置实时设置浮窗
- 本项目基于 [MIT License](LICENSE) 开源。
