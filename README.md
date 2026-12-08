# opencv_findimage

基于 OpenCV + ONNX Runtime 封装的 Windows 自动化基础能力 DLL。通过 `syscall` 动态调用（无需 cgo），适合 Go/Wails 项目集成，实现**找图、截图、OCR、鼠标键盘模拟、UI 探测、目标检测**等通用能力。

## 功能模块

| 模块 | 能力 | 文档 |
|---|---|---|
| 找图寻路 | 单/多目标模板匹配（内存字节/BGRA 直传/多尺度）、区域颜色占比、连通域、泛洪填充、网格地图 + A* 寻路、边缘检测、朝向角度、直方图对比、动作检测、地图拼接 | — |
| WGC 截图 | Windows Graphics Capture 窗口/显示器截图（D3D11 + WinRT），输出 BGRA 或 PNG | — |
| OCR | PP-OCRv5 离线引擎（DBNet 检测 + 方向分类 + CTC 识别），中英繁数字混合，模型嵌入 DLL 零外部文件 | [OCR_OPS.md](OCR_OPS.md) |
| 高级视觉 | ONNX 目标检测（YOLO v5/v8/v11 导出自适应）、HSV 色彩连通域（H 环绕）、轮廓形态学筛选（圆度/长宽比等）、圆形环跟踪 | [VISION_OPS.md](VISION_OPS.md) |
| 输入模拟 | SendInput 驱动级鼠标/键盘：移动、点击、拖拽、滚轮、组合键、文本输入、窗口感知坐标 | [INPUT_OPS.md](INPUT_OPS.md) |
| MSAA 探测 | IAccessible 子元素树查找、属性读写、默认操作（GIT 跨线程 marshaling） | [MSAA_OPS.md](MSAA_OPS.md) |
| 摄像头采集 | Media Foundation 设备枚举、抓帧、RTSP/URL 流、预览 | — |
| 调试悬浮窗 | 独立置顶预览窗口：显示帧、框选取坐标、点击回传、快照存盘 | — |

## 快速开始（下载预编译版，无需编译）

到 [Releases](https://github.com/aRushiruhua/win-automation-dll/releases) 下载 `win-automation-dll-vX.X.X-win-x64.zip`，解压得到 4 个 DLL：

```
opencv_findimage.dll              # 主 DLL（OCR 模型已内嵌）
opencv_world4100.dll              # OpenCV 运行时
opencv_videoio_ffmpeg4100_64.dll  # OpenCV 视频运行时
onnxruntime.dll                   # 推理引擎
```

放到你的 exe 同目录即可加载使用。环境要求：Windows 10 1903+ x64。

## 快速上手（Go 调用示例）

```go
package main

import (
	"fmt"
	"golang.org/x/sys/windows"
)

func main() {
	dll, _ := windows.LoadDLL("opencv_findimage.dll")
	procFind, _ := dll.FindProc("FindImageOneFromMemory")
	procErr, _ := dll.FindProc("FindImageGetLastError")

	// 大图字节 + 模板字节 + 算法索引(0=TM_CCOEFF_NORMED)
	var x, y, score float64
	ret, _, _ := procFind.Call(
		uintptr(unsafe.Pointer(&scene[0])), uintptr(len(scene)),
		uintptr(unsafe.Pointer(&tpl[0])), uintptr(len(tpl)),
		0, uintptr(unsafe.Pointer(&x)), uintptr(unsafe.Pointer(&y)), uintptr(unsafe.Pointer(&score)),
	)
	if ret != 0 {
		code, _, _ := procErr.Call()
		fmt.Println("failed, code =", code)
	}
}
```

所有模块统一约定：返回 `int`，`0` 成功 / `<0` 失败，错误详情通过各模块 `XxxGetLastError()` 获取。

## 项目结构

```
opencv_findimage/
├── src/                      # C++ 源码
│   ├── opencv_findimage.cpp  # 找图/寻路/朝向检测
│   ├── wgc_capture.cpp       # WGC 截图（D3D11 + WinRT）
│   ├── ocr.cpp               # PP-OCRv5 OCR（onnxruntime）
│   ├── vision_ops.cpp        # 目标检测/HSV/形态学/环跟踪
│   ├── input_ops.cpp         # SendInput 鼠标键盘
│   ├── msaa_ops.cpp          # MSAA 窗口探测
│   ├── capture_ops.cpp       # 摄像头/视频流（Media Foundation）
│   ├── dbg_view_ops.cpp      # 调试悬浮窗
│   └── opencv_findimage.def  # 导出符号表
├── tools/                    # 测试程序 + OpenCV SDK 放置处（不入库）
├── third_party/
│   └── models/               # PP-OCRv5 模型（编译时嵌入 DLL，已入库）
├── CMakeLists.txt
└── build.bat                 # 一键构建脚本
```

## 环境准备

- Windows 10 1903+（WGC 要求）
- Visual Studio 2022（含 C++ 桌面开发与 CMake）
- [OpenCV 4.10.0 Windows 预编译包](https://opencv.org/releases/)：解压到 `tools/opencv/`，保证存在 `tools/opencv/build/x64/vc16/lib`
- [onnxruntime-win-x64-1.20.1](https://github.com/microsoft/onnxruntime/releases/tag/v1.20.1)：解压到 `third_party/onnxruntime/`，目录名为 `onnxruntime-win-x64-1.20.1`

> 以上大体积二进制不入 Git 仓库，按上述路径放置即可。OCR 模型已在 `third_party/models/` 内，随编译嵌入 DLL。

## 编译

双击或执行：

```bat
build.bat
```

输出：

```
build\bin\Release\opencv_findimage.dll
build\lib\Release\opencv_findimage.lib
```

## 运行时依赖

将以下 DLL 与 `opencv_findimage.dll` 放同一目录（构建后已自动复制到输出目录）：

- `opencv_world4100.dll`
- `opencv_videoio_ffmpeg4100_64.dll`
- `onnxruntime.dll`
- VC++ 运行库（`MSVCP140.dll` / `VCRUNTIME140.dll`，一般系统已带）

## 文档

- [OCR 文字识别模块](OCR_OPS.md)
- [高级视觉模块（目标检测/HSV/形态学/环跟踪）](VISION_OPS.md)
- [鼠标键盘输入模拟](INPUT_OPS.md)
- [MSAA 窗口探测](MSAA_OPS.md)

## License

[MIT](LICENSE)

