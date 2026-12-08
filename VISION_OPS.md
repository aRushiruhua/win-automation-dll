# 渔场视觉模块 (vision_ops)

## 核心算法 vs 游戏应用（重要：本模块全部是通用算法）

**DLL 里没有任何游戏概念**。渔场命名只是参考 MaaPetit 的示例语境，游戏语义完全由参数表达——换游戏零改码，只换参数：

| 通用核心算法 | DLL 导出（渔场名 + 通用别名） | 游戏应用 = 算法 + 参数 |
|---|---|---|
| YOONX 目标检测 | `FishDet*` / `Det*`（别名） | 鱼影检测 = 换你自训的 onnx 模型 |
| HSV 色彩连通域（含 H 环绕） | `FindColorBlobHSV` | 红色张力环 = H 传 160~10；金边鱼 = H 传 20~35 |
| 轮廓形态学度量筛选 | `FindShapeFiltered` | 鱼影筛选 = 圆度>0.3；长条 = aspect>3 |
| 圆形仪表盘/环跟踪 | `TensionRing*` / `RingTrack*`（别名） | 张力环 = 红色 HSV + RingTrack；进度圈/罗盘/准星同理 |
| 模板匹配 / OCR / 方向检测 / 网格寻路 | v1~v6 既有导出 | 任意游戏通用 |

通用别名导出（`DetInit` / `DetFromBGRA` / `DetFromBytes` / `DetShutdown` / `DetIsReady` / `RingTrackFromBGRA` / `RingTrackFromBytes`）与渔场命名**同内核一字不差转发**，构建通用视觉引擎时用别名命名。

Go 侧对应别名方法（Go 封装层，推荐通用引擎用这组）：

```go
s.DetectInit("models/any_target.onnx", 0, 0)   // 任意自训 YOONX 模型
dets, _ := s.DetectBGRA(pixels, w, h, 0.35, 0.45)
ring, _ := s.TrackRing(pixels, w, h, Region{}, HsvRange{160, 10, 80, 255, 80, 255}, 5, 150)
```

---

对标 MaaPetit 视觉层的四件套，全部离线运行，无任何外部依赖：

1. **FishDet*** — YOLO ONNX 目标检测（鱼影检测, v5/v8/v11 导出布局自适应）
2. **FindColorBlobHSV** — HSV 色彩特征连通域（支持 H 环绕, 红色双区间并集）
3. **FindShapeFiltered** — 轮廓形态学筛选（圆度/密实度/延展度/长宽比）
4. **TensionRing*** — 张力环跟踪（环心/半径/填充比/张力方向角）

- 引擎依赖：`onnxruntime.dll` + OpenCV（随 DLL 一起分发）
- 检测模型（如 `fish_det.onnx`）**从文件加载**，可自行换模型/换路径重训，不嵌入 DLL
- 线程安全设计与 OCR 模块一致：引擎原子快照，多 Go 协程可并行调用

---

## 〇、Go 结构体映射

```go
// FishDetResult (pragma pack 8, 32 字节)
type FishDetResult struct {
    CenterX, CenterY, Width, Height float32 // 检测框(原图坐标)
    Confidence                       float32 // 置信度 0~1
    ClassId, Reserved                int32
}

// HsvBlob (pragma pack 8, 48 字节)
type HsvBlob struct {
    CenterX, CenterY, Area           int32 // 中心 + 像素面积
    BoundX, BoundY, BoundW, BoundH   int32 // 边界框
    MeanH, MeanS, MeanV, Reserved   int32 // 区域平均 HSV (H 0~179)
}

// ShapeInfo (pragma pack 8, 56 字节)
type ShapeInfo struct {
    CenterX, CenterY, Area           int32
    BoundX, BoundY, BoundW, BoundH   int32
    Circularity, Solidity, Extent, Aspect float32 // 形状度量
    Reserved                         [2]int32
}

// TensionRingInfo (pragma pack 8, 32 字节)
type TensionRingInfo struct {
    CenterX, CenterY, Radius        float32 // 环心 + 半径
    FillRatio, AngleDeg             float32 // 填充比 + 张力方向角
    Area                             int32
    Reserved                         [3]int32
}
```

> Go 结构体顺序必须与 C 完全一致，`float32/int32` 混排 + `pragma pack(8)` 已对齐。

## 一、生命周期（3 个）

### 1. FishDetInit

```go
ret, _, _ := procFishDetInit.Call(
    uintptr(unsafe.Pointer(&[]byte("models/fish_det.onnx\x00")[0])), // modelPath (UTF-8)
    uintptr(numClasses),  // 0 = 自动
    uintptr(inputSize),   // 0 = 读模型 / 动态默认 640
)
```

**返回**: `0` 成功；`-2` 模型加载失败；`-5` 参数空

从文件加载 YOLO ONNX 检测模型，程序启动时调用一次。自动识别两种输出布局：

| 布局 | 输出形状 | 类别分起始通道 | 说明 |
|---|---|---|---|
| v8/v11 | `[1, 4+nc, N]` | 第 4 通道 | 无 obj 通道 |
| v5 | `[1, 5+nc, N]` | 第 5 通道 | 第 4 通道为 obj |

`numClasses` 传正数时自动匹配两种布局；传 `0` 按通道数反推（v8 假设）。

### 2. FishDetShutdown / 3. FishDetIsReady

```go
procFishDetShutdown.Call()
ret, _, _ := procFishDetIsReady.Call()   // 1=可用
```

---

## 二、YOLO 目标检测（2 个）

### 4. FishDetFromBGRA

```go
// Go 封装写法（推荐）:
results, err := s.FishDetFromBGRA(pixels, width, height, 0.35, 0.45)

// 裸 syscall 写法: confMilli/iouMilli 为千分位整数（350=0.350）。
// （Go 的 syscall 无法按值传 float, 故 DLL ABI 用整数千分位）
var results [64]FishDetResult
var count int32
ret, _, _ := procFishDetFromBGRA.Call(
    uintptr(unsafe.Pointer(&pixels[0])),  // bgraPixels: WgcCaptureWindow 输出直传
    uintptr(width), uintptr(height),
    uintptr(350),                          // confMilli: 置信度阈值 0.350
    uintptr(450),                          // iouMilli: NMS IoU 阈值 0.450
    uintptr(unsafe.Pointer(&results[0])),
    uintptr(len(results)),                 // maxResults
    uintptr(unsafe.Pointer(&count)),
)
n := int32(ret)  // >=0: 检出数量; 负数: 错误码
```

**管线**: letterbox(114 填充) → blobFromImage(BGR→RGB, /255, NCHW) → ONNX 推理 → 解码 + 置信度过滤 → NMS → 坐标映射回原图 → 按置信度降序。

**结果坐标 = 原图坐标**（letterbox 的缩放与 padding 已反向还原）。

### 5. FishDetFromBytes

同上，第一个参数改为 PNG/JPG 编码字节 + 字节数。

---

## 三、HSV 色彩连通域（2 个）

### 6. FindColorBlobHSV

```go
var blobs [32]HsvBlob
var count int32
ret, _, _ := procFindColorBlobHSV.Call(
    uintptr(unsafe.Pointer(&pixels[0])), uintptr(width), uintptr(height),
    uintptr(0), uintptr(0), uintptr(0), uintptr(0),   // region: x,y,w,h (0=全图)
    uintptr(160), uintptr(10),                          // hMin,hMax: 红色环绕区间
    uintptr(80), uintptr(255),                          // sMin,sMax
    uintptr(80), uintptr(255),                          // vMin,vMax
    uintptr(20),                                        // minArea: 最小像素面积
    uintptr(unsafe.Pointer(&blobs[0])), uintptr(len(blobs)),
    uintptr(unsafe.Pointer(&count)),
)
```

| 参数 | 类型 | 说明 |
|---|---|---|
| hMin/hMax | `int32` | H 范围 0~179；**hMin > hMax 自动环绕并集**（红色必用） |
| sMin/sMax | `int32` | S 范围 0~255 |
| vMin/vMax | `int32` | V 范围 0~255 |
| minArea | `int32` | 最小面积过滤 |

**返回** `>=0` 检出数量（按面积降序）；`0` 无匹配；负数错误码。

每个 blob 带精确的**区域平均 HSV**（掩码内均值，非包围框均值）——可用来区分普通鱼影/金边鱼影的色彩倾向。

### 7. FindColorBlobHSVFromBytes — 同上，图片编码字节输入

---

## 四、轮廓形态学筛选（2 个）

### 8. FindShapeFiltered

```go
// Go 封装（推荐）:
shapes, err := s.FindShapeFiltered(pixels, w, h, Region{}, HsvRange{0,179, 0,40, 200,255},
    ShapeFilter{CloseKernel: 5, MinArea: 50, MinCircularity: 0.3})

// 裸 syscall 写法: 5 个形状阈值全为千分位整数（350=0.350, 0=不限）。
var shapes [32]ShapeInfo
var count int32
ret, _, _ := procFindShapeFiltered.Call(
    uintptr(unsafe.Pointer(&pixels[0])), uintptr(width), uintptr(height),
    uintptr(0), uintptr(0), uintptr(0), uintptr(0),      // region
    uintptr(100), uintptr(120),                           // H: 深色鱼影范围(示例)
    uintptr(60), uintptr(255), uintptr(50), uintptr(255), // S,V
    uintptr(5),                                           // closeKernel: 闭运算核
    uintptr(50), uintptr(0),                              // minArea, maxArea(0=不限)
    uintptr(300), uintptr(500), uintptr(300),             // 圆度/密实度/延展度(0=不限)
    uintptr(0), uintptr(0),                               // aspect 范围(0=不限)
    uintptr(unsafe.Pointer(&shapes[0])), uintptr(len(shapes)),
    uintptr(unsafe.Pointer(&count)),
)
```

**管线**: `inRange`(HSV, 含 H 环绕) → `morphologyEx CLOSE`(闭运算填小洞) → `findContours` → 形状度量过滤 → 按面积降序输出。

| 度量 | 公式 | 圆/鱼影含义 |
|---|---|---|
| circularity | `4πA/P²` | 圆=1；鱼影越圆润越高 |
| solidity | `A/凸包A` | 凹陷/锯齿越少越高 |
| extent | `A/外接框A` | 充满边界框的程度 |
| aspect | `宽/高` | 长条形 vs 方圆形 |

**返回** `>=0` 数量；`0` 无匹配；负数错误码。

### 9. FindShapeFilteredFromBytes — 同上，图片编码字节输入

---

## 五、张力环跟踪（2 个）

### 10. TensionRingFromBGRA

```go
var ring TensionRingInfo
ret, _, _ := procTensionRingFromBGRA.Call(
    uintptr(unsafe.Pointer(&pixels[0])), uintptr(width), uintptr(height),
    uintptr(0), uintptr(0), uintptr(0), uintptr(0),      // region: 环所在区域(传小区域更稳)
    uintptr(160), uintptr(10),                            // H: 红色(红线张力环)
    uintptr(80), uintptr(255), uintptr(80), uintptr(255), // S,V
    uintptr(5),                                           // closeKernel
    uintptr(150),                                         // minArea: 环 mask 最小面积
    uintptr(unsafe.Pointer(&ring)),
)
found := int32(ret) == 1
```

**管线**: HSV 掩码（含 H 环绕，红线直接传红色范围）→ 闭运算 → 最大轮廓 → `minEnclosingCircle` 求环心/半径 → 质心方向角 + 填充占比。

**返回**: `1` 找到环；`0` 未找到（面积不足/无匹配）；负数错误码。

**Go 侧决策用法**（拉鱼泄力防断线）：

| 字段 | 用途 |
|---|---|
| `FillRatio` | 持续上升接近 1 → 张力过高，需要泄力（松线/停拉） |
| `AngleDeg` | 张力峰值在环上的方向（0=右, 90=下, 顺时针） |
| `Radius` | 环大小突变 = 场景/镜头切换，重置跟踪状态 |

### 11. TensionRingFromBytes — 同上，图片编码字节输入

---

## 六、错误码 / GetLastError

```go
errPtr, _, _ := procVisionGetLastError.Call()
errMsg := windows.BytePtrToString((*byte)(unsafe.Pointer(errPtr)), 1024)
```

| 错误码 | 含义 |
|---|---|
| `0` | 成功（检测类返回数量） |
| `-1` | 引擎未初始化（先 FishDetInit） |
| `-2` | 模型加载失败 |
| `-3` | 图片解码失败 |
| `-4` | 推理失败 |
| `-5` | 参数非法（空指针/尺寸非法） |

---

## 七、HSV 调参速查

| 目标 | H 范围 | S | V | 备注 |
|---|---|---|---|---|
| 红色（红线/红环） | `160~10`（环绕） | 80~255 | 80~255 | **必用环绕写法** |
| 蓝色（蓝鱼影） | 100~130 | 80~255 | 60~255 | |
| 黄色/金色（金边鱼） | 20~35 | 80~255 | 120~255 | V 高亮区分金边 |
| 深色鱼影（暗轮廓） | 0~179 | 0~255 | 0~80 | 低 V 捕捉暗影 |

> OpenCV 的 H 是 0~179（除以 2），与取色器 0~359 的关系：`cvH = h/2`。
> 实机调参建议：用 DbgViewShowBGRA 打开预览窗口，配合本表试出 S/V 边界。
