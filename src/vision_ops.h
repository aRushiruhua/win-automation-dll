// ================================================================
//  vision_ops.h — 渔场视觉四件套（对标 MaaPetit 视觉层）
//
//  1. FishDet*       — YOLO ONNX 目标检测（鱼影/任意目标, v5/v8/v11 布局自适应）
//  2. FindColorBlobHSV — HSV 色彩特征连通域（支持 H 环绕, 红色双区间并集）
//  3. FindShapeFiltered — 轮廓形态学筛选（圆度/密实度/延展度/长宽比）
//  4. TensionRingFromBGRA — 张力环跟踪（环心/半径/填充比/张力方向角）
//
//  依赖: onnxruntime.dll + OpenCV（随 DLL 一起分发, 复用 OCR 模块的推理设施风格）
//  输入: BGRA 裸像素可直接接 WgcCaptureWindow 输出；或 PNG/JPG 编码字节
// ================================================================

#ifndef VISION_OPS_H
#define VISION_OPS_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

#ifdef VISION_OPS_EXPORTS
#define VISION_API __declspec(dllexport)
#else
#define VISION_API __declspec(dllimport)
#endif

// 错误码: >=0 成功(检测类返回数量), 负数=失败
#define VISION_OK                  0
#define VISION_ERR_NOT_INITIALIZED -1   // 引擎未初始化
#define VISION_ERR_MODEL_LOAD      -2   // 模型加载失败
#define VISION_ERR_DECODE          -3   // 图片解码失败
#define VISION_ERR_INFER           -4   // 推理失败
#define VISION_ERR_INVALID_PARAM   -5   // 参数非法

// ===== YOLO 检测结果 =====
#pragma pack(push, 8)
typedef struct FishDetResult {
    float centerX;      // 检测框中心X（原图坐标）
    float centerY;      // 检测框中心Y（原图坐标）
    float width;        // 检测框宽
    float height;       // 检测框高
    float confidence;   // 置信度 0~1
    int   classId;      // 类别 ID
    int   reserved;     // 保留对齐
} FishDetResult;

// ===== HSV 连通域结果 =====
typedef struct HsvBlob {
    int centerX;        // 区域中心X
    int centerY;        // 区域中心Y
    int area;           // 区域像素数
    int boundX;         // 边界框左上角X
    int boundY;         // 边界框左上角Y
    int boundW;         // 边界框宽度
    int boundH;         // 边界框高度
    int meanH;          // 区域平均 H (0~179, OpenCV 约定)
    int meanS;          // 区域平均 S (0~255)
    int meanV;          // 区域平均 V (0~255)
    int reserved;       // 保留对齐
} HsvBlob;

// ===== 形态学筛选后的轮廓 =====
typedef struct ShapeInfo {
    int centerX;        // 轮廓中心X
    int centerY;        // 轮廓中心Y
    int area;           // 轮廓面积（像素数）
    int boundX;         // 边界框左上角X
    int boundY;         // 边界框左上角Y
    int boundW;         // 边界框宽度
    int boundH;         // 边界框高度
    float circularity;  // 圆度 = 4πA/P² , 圆=1.0, 越圆越大
    float solidity;     // 密实度 = A/凸包面积, 凹陷越少越大
    float extent;       // 延展度 = A/外接矩形面积, 矩形≈1
    float aspect;       // 长宽比 = bbox宽/高
    int   reserved[2];  // 保留对齐
} ShapeInfo;

// ===== 张力环跟踪结果 =====
typedef struct TensionRingInfo {
    float centerX;      // 环心X
    float centerY;      // 环心Y
    float radius;       // 环半径（像素）
    float fillRatio;    // 填充占比 = mask面积/圆盘面积, 0~1+
    float angleDeg;     // 张力方向角（质心相对环心, 0~360, 0=右, 90=下）
    int   area;         // mask 像素面积
    int   reserved[3];  // 保留对齐
} TensionRingInfo;
#pragma pack(pop)

// ================================================================
//  1. YOLO ONNX 目标检测（鱼影检测）
// ================================================================

/*
 * FishDetInit — 从文件加载 YOLO ONNX 检测模型
 *   modelPath:  UTF-8 路径, 如 "models/fish_det.onnx"
 *   numClasses: 类别数; <=0 = 自动（v8/v11 布局: 通道数-4）
 *               传入正数时自动识别 v5(带obj通道)/v8 布局
 *   inputSize:  模型输入边长（方形 letterbox）; <=0 = 从模型读取, 动态尺寸默认 640
 * 返回 0 成功
 */
VISION_API int FishDetInit(const char* modelPath, int numClasses, int inputSize);

/* FishDetShutdown — 释放检测引擎（并发推理中调用安全, 引擎由最后一个线程释放） */
VISION_API void FishDetShutdown(void);

/* FishDetIsReady — 引擎可用返回 1 */
VISION_API int FishDetIsReady(void);

/*
 * FishDetFromBGRA — 检测 BGRA 裸像素中的目标（可直接接 WgcCaptureWindow 输出）
 *   bgraPixels: BGRA 布局, stride = width*4, top-down, 调用期间保持有效
 *   width/height: 图像宽高
 *   confMilli:    置信度阈值, 千分位整数 (350 = 0.350, 建议 250~500)
 *                 （Go syscall 无法按值传 float, 故用整数千分位）
 *   iouMilli:     NMS IoU 阈值, 千分位 (450 = 0.450)
 *   results:      [out] 调用方预分配数组
 *   maxResults:   数组容量
 *   outCount:     [out] 实际数量（超过容量截断）
 * 返回 >=0 成功（返回数量）; 负数 = 错误码
 */
VISION_API int FishDetFromBGRA(
    const uint8_t* bgraPixels, int width, int height,
    int confMilli, int iouMilli,
    FishDetResult* results, int maxResults, int* outCount
);

/* FishDetFromBytes — 检测 PNG/JPG 编码字节中的目标（内部解码） */
VISION_API int FishDetFromBytes(
    const uint8_t* imageBytes, int imageSize,
    int confMilli, int iouMilli,
    FishDetResult* results, int maxResults, int* outCount
);

// ================================================================
//  2. HSV 色彩特征连通域
// ================================================================

/*
 * FindColorBlobHSV — HSV 空间颜色连通域查找
 *   hMin/hMax: H 范围 0~179（OpenCV 约定）; hMin > hMax 时自动做环绕并集,
 *              例如红: hMin=160, hMax=10 → [160,179]∪[0,10]
 *   sMin/sMax: S 范围 0~255; vMin/vMax: V 范围 0~255
 *   minArea:   最小像素面积过滤
 * 返回 >=0 成功（返回数量）; 0 = 无匹配; 负数 = 错误码
 */
VISION_API int FindColorBlobHSV(
    const uint8_t* bgraPixels, int width, int height,
    int regionX, int regionY, int regionW, int regionH,
    int hMin, int hMax, int sMin, int sMax, int vMin, int vMax,
    int minArea,
    HsvBlob* blobs, int maxBlobs, int* outCount
);

/* FindColorBlobHSVFromBytes — 同上, PNG/JPG 编码字节输入 */
VISION_API int FindColorBlobHSVFromBytes(
    const uint8_t* imageBytes, int imageSize,
    int regionX, int regionY, int regionW, int regionH,
    int hMin, int hMax, int sMin, int sMax, int vMin, int vMax,
    int minArea,
    HsvBlob* blobs, int maxBlobs, int* outCount
);

// ================================================================
//  3. 轮廓形态学筛选
// ================================================================

/*
 * FindShapeFiltered — HSV 掩码 → 形态学闭运算 → findContours → 形状度量筛选
 *
 * 管线: inRange(含H环绕) → morphologyEx CLOSE(闭运算填小洞) → findContours
 *       → 面积/圆度/密实度/延展度/长宽比 过滤 → 输出 ShapeInfo
 *
 * 形状度量阈值全部用千分位整数（350 = 0.350, 0 = 不限）——Go syscall 友好:
 *   closeKernel:      闭运算核大小 (0=跳过闭运算, 建议 3~7)
 *   minArea/maxArea:  面积范围过滤 (maxArea<=0 = 不限)
 *   minCircularityM:  最小圆度千分位 (圆=1000, 建议 300~800)
 *   minSolidityM:    最小密实度千分位 (建议 500~900)
 *   minExtentM:      最小延展度千分位
 *   aspectMinM/aspectMaxM: 长宽比千分位 (0~0 = 不限; 宽/高, 900=0.9)
 * 返回 >=0 成功（返回数量）; 0 = 无匹配; 负数 = 错误码
 */
VISION_API int FindShapeFiltered(
    const uint8_t* bgraPixels, int width, int height,
    int regionX, int regionY, int regionW, int regionH,
    int hMin, int hMax, int sMin, int sMax, int vMin, int vMax,
    int closeKernel, int minArea, int maxArea,
    int minCircularityM, int minSolidityM, int minExtentM,
    int aspectMinM, int aspectMaxM,
    ShapeInfo* shapes, int maxShapes, int* outCount
);

/* FindShapeFilteredFromBytes — 同上, PNG/JPG 编码字节输入 */
VISION_API int FindShapeFilteredFromBytes(
    const uint8_t* imageBytes, int imageSize,
    int regionX, int regionY, int regionW, int regionH,
    int hMin, int hMax, int sMin, int sMax, int vMin, int vMax,
    int closeKernel, int minArea, int maxArea,
    int minCircularityM, int minSolidityM, int minExtentM,
    int aspectMinM, int aspectMaxM,
    ShapeInfo* shapes, int maxShapes, int* outCount
);

// ================================================================
//  4. 张力环跟踪
// ================================================================

/*
 * TensionRingFromBGRA — 钓鱼拉线张力环跟踪（单目标）
 *
 * 管线: HSV 掩码（含H环绕, 红线直接传红色范围）→ 闭运算 → 最大轮廓
 *       → minEnclosingCircle 求环心/半径 → 质心方向角 + 填充占比
 *
 *   Go 侧用法:
 *     fillRatio 持续上升接近 1 → 张力过高, 泄力(松手/反向)
 *     angleDeg  → 张力峰值在环上的方向
 *   minArea: 最小 mask 面积过滤（小于则认为无环, 返回 0）
 * 返回 1=找到环, 0=未找到, 负数=错误码
 */
VISION_API int TensionRingFromBGRA(
    const uint8_t* bgraPixels, int width, int height,
    int regionX, int regionY, int regionW, int regionH,
    int hMin, int hMax, int sMin, int sMax, int vMin, int vMax,
    int closeKernel, int minArea,
    TensionRingInfo* outRing
);

/* TensionRingFromBytes — 同上, PNG/JPG 编码字节输入 */
VISION_API int TensionRingFromBytes(
    const uint8_t* imageBytes, int imageSize,
    int regionX, int regionY, int regionW, int regionH,
    int hMin, int hMax, int sMin, int sMax, int vMin, int vMax,
    int closeKernel, int minArea,
    TensionRingInfo* outRing
);

/* VisionGetLastError — 最近一次错误详情 (UTF-8, thread_local) */
VISION_API const char* VisionGetLastError(void);

#ifdef __cplusplus
}
#endif

#endif // VISION_OPS_H
