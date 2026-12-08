// ================================================================
//  ocr.h — PP-OCRv5 (PaddleOCR) 离线文字识别接口
//
//  引擎: PaddleOCR PP-OCRv5 mobile 模型 (det + rec + cls)
//        通过 ONNX Runtime 推理，模型已嵌入 DLL 内部，
//        支持简体中文/繁体中文/英文/数字/常用符号混合识别，
//        用户无需下载任何语言包。
//
//  依赖: onnxruntime.dll (随 DLL 一起分发)
// ================================================================

#ifndef OCR_OPS_H
#define OCR_OPS_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

#ifdef OCR_OPS_EXPORTS
#define OCR_API __declspec(dllexport)
#else
#define OCR_API __declspec(dllimport)
#endif

// 错误码: 0=成功, 负数=失败
#define OCR_OK                    0
#define OCR_ERR_NOT_INITIALIZED  -1
#define OCR_ERR_NO_ENGINE        -2   // 模型加载失败
#define OCR_ERR_DECODE_FAILED    -3   // 图片解码失败
#define OCR_ERR_BUFFER_TOO_SMALL -4   // 输出缓冲区不足
#define OCR_ERR_RECOGNIZE_FAILED -5   // 推理失败
#define OCR_ERR_INVALID_PARAM    -6

// 单行识别结果（带四点位置框，顺时针: 左上/右上/右下/左下）
#pragma pack(push, 8)
typedef struct OcrLineResult {
    int   x1, y1;      // 左上
    int   x2, y2;      // 右上
    int   x3, y3;      // 右下
    int   x4, y4;      // 左下
    float score;        // 识别置信度 0~1
    int   reserved;     // 保留对齐
    char  text[128];    // UTF-8 文本（超长截断）
} OcrLineResult;
#pragma pack(pop)

/*
 * OcrInit — 初始化 OCR 引擎（从 DLL 内嵌资源加载模型）
 * 首次调用约需 0.5~1 秒，返回 0=成功
 */
OCR_API int  OcrInit(void);

/* OcrShutdown — 释放引擎 */
OCR_API void OcrShutdown(void);

/* OcrIsSupported — 引擎可用返回 1 */
OCR_API int  OcrIsSupported(void);

/*
 * OcrFindTextFromBytes — 识别图片编码字节中的全部文字
 *   imageBytes: PNG/JPG/BMP 等任意 OpenCV 可解码格式
 *   languageTag: 忽略（v5 单模型已通吃简繁英），传 NULL 即可
 *   outText: UTF-8 文本，各文本行以 '\n' 分隔
 *   inoutTextSize: [入]容量 [出]实际所需字节数(含\0)
 * 返回 0 成功; OCR_ERR_BUFFER_TOO_SMALL 时按新 size 重分配再调
 */
OCR_API int  OcrFindTextFromBytes(
    const uint8_t* imageBytes,
    int            imageSize,
    const char*    languageTag,
    char*          outText,
    int*           inoutTextSize
);

/*
 * OcrFindTextFromBytesRegion — 识别 JPEG/PNG 编码图片中指定矩形区域的全部文字
 *   Go 侧直接传截屏字节 + 区域矩形, 免去 Go 侧 jpeg→BGRA 解码与像素转换
 *   (v2.1.0 新增; 解码/裁剪/OCR 全在 DLL 内完成, 单次内存拷贝)。
 *
 *   regionX/Y:     区域左上角 (负值按 0 处理)
 *   regionW/H:     区域宽高 (<=0 表示取到图片右/下边缘)
 *   其余参数与返回值同 OcrFindTextFromBytes
 */
OCR_API int  OcrFindTextFromBytesRegion(
    const uint8_t* imageBytes,
    int            imageSize,
    int            regionX, int regionY, int regionW, int regionH,
    char*          outText,
    int*           inoutTextSize
);

/* OcrFindTextFromBGRA — 识别 BGRA 裸像素（可直接接 WgcCaptureWindow 输出） */
OCR_API int  OcrFindTextFromBGRA(
    const uint8_t* bgraPixels,
    int            width,
    int            height,
    const char*    languageTag,
    char*          outText,
    int*           inoutTextSize
);

/*
 * OcrFindLinesFromBytes — 识别并返回每行文字 + 位置框 + 置信度
 *   results: 调用方预分配数组; maxResults: 数组容量
 *   outCount: [出] 实际行数（超过 maxResults 时截断）
 */
OCR_API int  OcrFindLinesFromBytes(
    const uint8_t*   imageBytes,
    int              imageSize,
    const char*      languageTag,
    OcrLineResult*   results,
    int              maxResults,
    int*             outCount
);

/* OcrFindLinesFromBGRA — 同上，BGRA 裸像素输入 */
OCR_API int  OcrFindLinesFromBGRA(
    const uint8_t*   bgraPixels,
    int              width,
    int              height,
    const char*      languageTag,
    OcrLineResult*   results,
    int              maxResults,
    int*             outCount
);

/* OcrGetAvailableLanguages — 兼容接口，返回固定 "zh-Hans,zh-Hant,en" */
OCR_API int  OcrGetAvailableLanguages(char* outBuffer, int* bufferSize);

/* OcrGetLastError — 最近一次错误详情 (UTF-8) */
OCR_API const char* OcrGetLastError(void);

#ifdef __cplusplus
}
#endif

#endif // OCR_OPS_H
