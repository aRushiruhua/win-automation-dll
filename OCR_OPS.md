# OCR 文字识别模块 (ocr_ops)

基于 **PP-OCRv5**（PaddleOCR）离线引擎，模型已嵌入 DLL 内部，支持简体中文/繁体中文/英文/数字/常用符号混合识别，**用户无需下载任何语言包**。

- 引擎依赖：`onnxruntime.dll`（随 DLL 分发，放同一目录）
- 识别流水线：DBNet 文本检测 → 方向分类（0°/180°自动旋转）→ CTC 文字识别

---

## 一、生命周期函数（3 个）

### 1. OcrInit

```go
ret, _, _ := procOcrInit.Call()
```

| 参数 | 类型 | 说明 |
|---|---|---|
| 无 | - | - |

**返回值**: `0` 成功；`-2` 模型加载失败（见 OcrGetLastError）

初始化 OCR 引擎，从 DLL 内嵌资源加载 3 个模型。首次调用约需 0.5~1 秒（只加载一次，重复调用直接返回成功）。**程序启动时调用一次**。

### 2. OcrShutdown

```go
procOcrShutdown.Call()
```

释放引擎全部资源，程序退出时调用。

### 3. OcrIsSupported

```go
ret, _, _ := procOcrIsSupported.Call()   // 1=可用
```

引擎已初始化返回 `1`，否则 `0`。

---

## 二、纯文本识别（2 个）

识别图片中**全部文字**，多行以 `\n` 分隔返回，不带坐标信息。

### 4. OcrFindTextFromBytes

```go
ret, _, _ := procOcrFindTextFromBytes.Call(
    uintptr(unsafe.Pointer(&imgBytes[0])),  // imageBytes: 图片字节
    uintptr(len(imgBytes)),                 // imageSize: 字节数
    0,                                      // languageTag: 忽略, 传 0/NULL
    uintptr(unsafe.Pointer(&outBuf[0])),    // outText: 输出缓冲区
    uintptr(unsafe.Pointer(&outSize)),      // inoutTextSize: int32 指针
)
```

| 参数 | 类型 | 说明 |
|---|---|---|
| imageBytes | `*uint8` | 图片编码字节（PNG/JPG/BMP/WEBP，任意 OpenCV 可解码格式） |
| imageSize | `int32` | 字节数 |
| languageTag | `*char` | **忽略**（v5 单模型通吃简繁英），传 `NULL` |
| outText | `*char` | [出] UTF-8 文本，多行以 `\n` 分隔 |
| inoutTextSize | `*int32` | [入] 缓冲区容量 [出] 实际所需字节数（含 `\0`） |

**返回**: `0` 成功；`-4` 缓冲区不足（`outSize` 已写入所需大小，重分配再调）；其他见错误码表

### 5. OcrFindTextFromBGRA

```go
ret, _, _ := procOcrFindTextFromBGRA.Call(
    uintptr(unsafe.Pointer(&pixels[0])),  // bgraPixels: BGRA 裸像素
    uintptr(width),                        // width
    uintptr(height),                       // height
    0,                                     // languageTag: 忽略
    uintptr(unsafe.Pointer(&outBuf[0])),   // outText
    uintptr(unsafe.Pointer(&outSize)),     // inoutTextSize
)
```

| 参数 | 类型 | 说明 |
|---|---|---|
| bgraPixels | `*uint8` | BGRA 像素数据（stride = width×4，top-down） |
| width / height | `int32` | 像素宽高 |
| 其余 | - | 同 OcrFindTextFromBytes |

**直接接 `WgcCaptureWindow` 的输出**，免 PNG 编码，速度最快。

---

## 三、带位置识别（2 个）★ 点击场景用这组

识别并返回**每行文字的四点坐标框 + 置信度**，适合"找到某文字 → 点击它"的场景。

### 6. OcrFindLinesFromBytes

```go
results := make([]OcrLineResult, 64)
var count int32
ret, _, _ := procOcrFindLinesFromBytes.Call(
    uintptr(unsafe.Pointer(&imgBytes[0])),
    uintptr(len(imgBytes)),
    0,                                          // languageTag: 忽略
    uintptr(unsafe.Pointer(&results[0])),       // results 数组
    uintptr(len(results)),                      // maxResults
    uintptr(unsafe.Pointer(&count)),            // outCount
)
```

### 7. OcrFindLinesFromBGRA

```go
ret, _, _ := procOcrFindLinesFromBGRA.Call(
    uintptr(unsafe.Pointer(&pixels[0])),
    uintptr(width),
    uintptr(height),
    0,
    uintptr(unsafe.Pointer(&results[0])),
    uintptr(len(results)),
    uintptr(unsafe.Pointer(&count)),
)
```

**共同参数说明**：

| 参数 | 类型 | 说明 |
|---|---|---|
| results | `*OcrLineResult` | [出] 结果数组（调用方预分配） |
| maxResults | `int32` | 数组容量 |
| outCount | `*int32` | [出] 实际行数（超出容量则截断） |

#### OcrLineResult 结构体（168 字节，pack(8)）

```go
// Go 侧定义 — 必须与 C 结构体内存布局一致
type OcrLineResult struct {
    X1, Y1 int32   // 左上角（客户区像素坐标）
    X2, Y2 int32   // 右上角
    X3, Y3 int32   // 右下角
    X4, Y4 int32   // 左下角
    Score  float32 // 识别置信度 0~1
    _      int32   // 保留对齐（勿用）
    Text   [128]byte // UTF-8 文本（\0 结尾，超长截断）
}
```

- 坐标为**截图坐标系下的客户区像素坐标**，可直接用于 `LeftClickInWindow(hwnd, x, y)`
- 文本行按阅读顺序排序（先上后下、先左后右）
- 中心点计算：`cx = (X1+X2+X3+X4)/4`，`cy = (Y1+Y2+Y3+Y4)/4`

---

## 四、辅助函数（3 个）

### 8. OcrGetAvailableLanguages

```go
buf := make([]byte, 64)
size := int32(len(buf))
ret, _, _ := procOcrGetAvailableLanguages.Call(
    uintptr(unsafe.Pointer(&buf[0])),
    uintptr(unsafe.Pointer(&size)),
)
// 固定返回 "zh-Hans,zh-Hant,en"（兼容旧接口保留）
```

### 9. OcrGetLastError

```go
ptr, _, _ := procOcrGetLastError.Call()
errMsg := windows.BytePtrToString((*byte)(unsafe.Pointer(ptr)))
```

返回最近一次 OCR 操作的错误详情（UTF-8 静态字符串），失败时调用排查用。

### 10. OcrDebugDet

```go
ptr, _, _ := procOcrDebugDet.Call(
    uintptr(unsafe.Pointer(&pixels[0])),
    uintptr(width),
    uintptr(height),
)
// 返回 "maxPred=0.99 contours=2 boxes=2 recH=48 clsHxW=48x192 dict=18383"
```

调试用：输入 BGRA 像素，返回 det 检测统计。**排查"识别不到文字"时用**：
- `maxPred < 0.3` → 检测模型没响应（图片太暗/模糊/文字太小）
- `contours=0` → 无文本区域
- `boxes=0`（但 contours>0）→ 框被过滤（尺寸/分数不足）

---

## 五、错误码表

| 错误码 | 值 | 含义 |
|---|---|---|
| OCR_OK | 0 | 成功 |
| OCR_ERR_NOT_INITIALIZED | -1 | 未调用 OcrInit |
| OCR_ERR_NO_ENGINE | -2 | 模型加载失败 |
| OCR_ERR_DECODE_FAILED | -3 | 图片解码失败（格式不支持/数据损坏） |
| OCR_ERR_BUFFER_TOO_SMALL | -4 | 输出缓冲区不足（按新 size 重分配再调） |
| OCR_ERR_RECOGNIZE_FAILED | -5 | 推理失败 |
| OCR_ERR_INVALID_PARAM | -6 | 参数无效 |

---

## 六、完整 Go 封装示例

```go
package wininput

import (
    "bytes"
    "fmt"
    "strings"
    "syscall"
    "unsafe"
)

var (
    procOcrInit              = mod.NewProc("OcrInit")
    procOcrShutdown          = mod.NewProc("OcrShutdown")
    procOcrFindTextFromBGRA  = mod.NewProc("OcrFindTextFromBGRA")
    procOcrFindLinesFromBGRA = mod.NewProc("OcrFindLinesFromBGRA")
    procOcrGetLastError      = mod.NewProc("OcrGetLastError")
)

// OcrLineResult 与 C 端 168 字节结构体一一对应
type OcrLineResult struct {
    X1, Y1, X2, Y2, X3, Y3, X4, Y4 int32
    Score                          float32
    _                              int32
    Text                           [128]byte
}

// OcrInit 初始化 OCR 引擎（NewSession 里调用一次）
func (s *Session) OcrInit() error {
    ret, _, _ := procOcrInit.Call()
    if ret != 0 {
        return fmt.Errorf("OcrInit 失败(%d): %s", int32(ret), s.OcrGetLastError())
    }
    return nil
}

func (s *Session) OcrShutdown()          { procOcrShutdown.Call() }

func (s *Session) OcrGetLastError() string {
    ptr, _, _ := procOcrGetLastError.Call()
    if ptr == 0 { return "" }
    return strings.Clone(windows.BytePtrToString((*byte)(unsafe.Pointer(ptr))))
}

// OcrFindText 识别全部文字（多行 \n 分隔）
// pixels/w/h 来自 s.WgcCaptureWindow(hwnd, timeoutMs)
func (s *Session) OcrFindText(pixels []byte, w, h int) (string, error) {
    buf := make([]byte, 4096)
    size := int32(len(buf))
    ret, _, _ := procOcrFindTextFromBGRA.Call(
        uintptr(unsafe.Pointer(&pixels[0])),
        uintptr(w), uintptr(h), 0,
        uintptr(unsafe.Pointer(&buf[0])),
        uintptr(unsafe.Pointer(&size)),
    )
    for ret == 4294967292 { // -4 (uint32 截断)
        buf = make([]byte, size)
        ret, _, _ = procOcrFindTextFromBGRA.Call(
            uintptr(unsafe.Pointer(&pixels[0])),
            uintptr(w), uintptr(h), 0,
            uintptr(unsafe.Pointer(&buf[0])),
            uintptr(unsafe.Pointer(&size)),
        )
    }
    if ret != 0 {
        return "", fmt.Errorf("OCR 失败(%d): %s", int32(ret), s.OcrGetLastError())
    }
    return string(buf[:size-1]), nil
}

// OcrFindLines 带位置识别
func (s *Session) OcrFindLines(pixels []byte, w, h int) ([]OcrLineResult, error) {
    results := make([]OcrLineResult, 64)
    var count int32
    ret, _, _ := procOcrFindLinesFromBGRA.Call(
        uintptr(unsafe.Pointer(&pixels[0])),
        uintptr(w), uintptr(h), 0,
        uintptr(unsafe.Pointer(&results[0])),
        uintptr(len(results)),
        uintptr(unsafe.Pointer(&count)),
    )
    if ret != 0 {
        return nil, fmt.Errorf("OCR 失败(%d): %s", int32(ret), s.OcrGetLastError())
    }
    return results[:count], nil
}

// OcrFindTextInWindow 截图窗口 + 识别 + 定位关键词行中心（客户区坐标）
// 返回 (中心x, 中心y, 是否找到)
func (s *Session) OcrFindTextInWindow(hwnd uintptr, keyword string, timeoutMs int) (int, int, bool, error) {
    pixels, w, h, err := s.WgcCaptureWindow(hwnd, timeoutMs)
    if err != nil {
        return 0, 0, false, fmt.Errorf("截图失败: %w", err)
    }
    lines, err := s.OcrFindLines(pixels, w, h)
    if err != nil {
        return 0, 0, false, err
    }
    for _, line := range lines {
        text := strings.TrimSpace(string(bytes.TrimRight(line.Text[:], "\x00")))
        if strings.Contains(text, keyword) {
            cx := (line.X1 + line.X2 + line.X3 + line.X4) / 4
            cy := (line.Y1 + line.Y2 + line.Y3 + line.Y4) / 4
            return int(cx), int(cy), true, nil
        }
    }
    return 0, 0, false, nil
}

// 用法示例：
//   s.OcrInit()                          // NewSession 里
//   defer s.OcrShutdown()
//   x, y, found, _ := s.OcrFindTextInWindow(hwnd, "领取", 100)
//   if found {
//       s.LeftClickInWindow(hwnd, int(x), int(y))
//   }
```

---

## 七、注意事项

1. **部署**：`opencv_findimage.dll`（21.7MB，含内嵌模型）+ `onnxruntime.dll`（11MB）放 exe 同目录
2. **首次调用** `OcrInit` 加载模型约 0.5~1 秒，建议放在 `NewSession` 里
3. **线程安全**：内部已加锁，多 goroutine 可并发调用
4. **单次识别耗时**：视文字行数，典型 1080p 窗口约 200~500ms
5. **识别精度技巧**：
   - 文字太小可先放大截图区域再识别
   - 深底浅字/浅底深字均可（灰度化前自动处理）
   - 置信度 `Score < 0.7` 的行建议按需过滤
6. **返回值截断**：`syscall.Call` 的 ret 是 uintptr，错误码 `-4` 会显示为 `4294967292`，比较时注意转 `int32`
