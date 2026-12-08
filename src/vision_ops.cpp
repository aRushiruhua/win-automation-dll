// ================================================================
//  vision_ops.cpp — 渔场视觉四件套实现
//
//  1. FishDet*          — YOLO ONNX 目标检测（letterbox + NMS + 布局自适应）
//  2. FindColorBlobHSV  — HSV 色彩连通域（H 环绕双区间并集）
//  3. FindShapeFiltered — 轮廓形态学筛选（圆度/密实度/延展度/长宽比）
//  4. TensionRing*      — 张力环跟踪（minEnclosingCircle + 质心方向角）
//
//  线程安全设计同 ocr.cpp: 引擎经 shared_ptr 原子发布,
//  推理入口原子快照, Shutdown 并发安全, 无 loader-lock 析构。
// ================================================================

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#define VISION_OPS_EXPORTS
#include "vision_ops.h"

#include <onnxruntime_cxx_api.h>
#include <opencv2/opencv.hpp>

#include <string>
#include <vector>
#include <mutex>
#include <memory>
#include <atomic>
#include <cstring>
#include <cmath>
#include <algorithm>
#include <fstream>

// ================================================================
//  全局状态 / 错误
// ================================================================

// 检测引擎全部不可变状态打包, 原子发布（同 OcrEngine 模式）
struct DetEngine {
    // 声明顺序即析构逆序: env 必须先于 session 声明（最后析构）
    std::unique_ptr<Ort::Env>     env;
    std::unique_ptr<Ort::Session> session;
    int inputSize  = 640;   // letterbox 方形边长
    int numClasses = 1;     // 类别数
    bool hasObj    = false; // true = v5 布局（第4通道为 obj, 类别分从第5通道起）
};

static std::mutex g_detInitMutex;   // 仅串行化 Init/Shutdown
// 槽故意 new 出且永不析构: 避免 DllMain/loader-lock 上下文中析构 ORT 线程池挂死
static std::shared_ptr<const DetEngine>* g_detEngine = new std::shared_ptr<const DetEngine>();

static thread_local std::string g_visionLastError;

static void SetVisionError(const std::string& msg) {
    g_visionLastError = msg;
}

static std::shared_ptr<const DetEngine> DetEngineSnapshot() {
    return std::atomic_load(g_detEngine);
}

// ================================================================
//  内部工具
// ================================================================

static cv::Mat MatFromBGRA(const uint8_t* bgraData, int width, int height) {
    if (!bgraData || width <= 0 || height <= 0) return cv::Mat();
    cv::Mat bgra(height, width, CV_8UC4, (void*)bgraData);
    cv::Mat bgr;
    cv::cvtColor(bgra, bgr, cv::COLOR_BGRA2BGR);
    return bgr;
}

static cv::Mat DecodeFromMemory(const uint8_t* data, int len) {
    if (!data || len <= 0) return cv::Mat();
    cv::Mat buf(1, len, CV_8UC1, (void*)data);
    return cv::imdecode(buf, cv::IMREAD_COLOR);
}

// 区域计算并裁剪: <=0 的宽高取到边缘, 越界自动钳制; 返回空 Mat 表示区域非法
static bool CropRegion(const cv::Mat& img, int& x, int& y, int& w, int& h, cv::Mat& out) {
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (w <= 0) w = img.cols - x;
    if (h <= 0) h = img.rows - y;
    if (x >= img.cols || y >= img.rows || w <= 0 || h <= 0) {
        SetVisionError("invalid region (out of bounds)");
        return false;
    }
    w = std::min(w, img.cols - x);
    h = std::min(h, img.rows - y);
    out = img(cv::Rect(x, y, w, h));
    return true;
}

// HSV 掩码: hMin > hMax 时做 H 环绕并集（红色: 160..10 → [160,179]∪[0,10]）
// 传入已 cvtColor 的 HSV 图（调用方转换一次, 多个操作共用）
static cv::Mat BuildHsvMask(const cv::Mat& hsv,
                            int hMin, int hMax, int sMin, int sMax, int vMin, int vMax) {
    cv::Mat mask;
    if (hMin <= hMax) {
        cv::inRange(hsv,
                    cv::Scalar(hMin, sMin, vMin),
                    cv::Scalar(hMax, sMax, vMax), mask);
    } else {
        cv::Mat m1, m2;
        cv::inRange(hsv,
                    cv::Scalar(hMin, sMin, vMin),
                    cv::Scalar(179, sMax, vMax), m1);
        cv::inRange(hsv,
                    cv::Scalar(0, sMin, vMin),
                    cv::Scalar(hMax, sMax, vMax), m2);
        cv::bitwise_or(m1, m2, mask);
    }
    return mask;
}

// 形态学闭运算（closeKernel<=0 跳过）: 填补掩码内小孔/小缺口
static cv::Mat MorphClose(const cv::Mat& mask, int closeKernel) {
    if (closeKernel <= 0) return mask;
    int k = closeKernel | 1;   // 保证奇数
    cv::Mat elem = cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(k, k));
    cv::Mat closed;
    cv::morphologyEx(mask, closed, cv::MORPH_CLOSE, elem);
    return closed;
}

// ================================================================
//  1. YOLO ONNX 目标检测
// ================================================================

VISION_API int FishDetInit(const char* modelPath, int numClasses, int inputSize) {
    std::lock_guard<std::mutex> lock(g_detInitMutex);
    if (*g_detEngine) return VISION_OK;
    if (!modelPath || !modelPath[0]) {
        SetVisionError("FishDetInit: modelPath is empty");
        return VISION_ERR_INVALID_PARAM;
    }

    // 读模型文件字节
    std::ifstream f(modelPath, std::ios::binary | std::ios::ate);
    if (!f) {
        SetVisionError(std::string("FishDetInit: cannot open model file: ") + modelPath);
        return VISION_ERR_MODEL_LOAD;
    }
    std::streamsize size = f.tellg();
    f.seekg(0, std::ios::beg);
    std::vector<uint8_t> modelData((size_t)size);
    if (size > 0 && !f.read((char*)modelData.data(), size)) {
        SetVisionError("FishDetInit: read model file failed");
        return VISION_ERR_MODEL_LOAD;
    }

    auto eng = std::make_unique<DetEngine>();
    try {
        eng->env.reset(new Ort::Env(ORT_LOGGING_LEVEL_WARNING, "fish_det"));
        Ort::SessionOptions opts;
        opts.SetIntraOpNumThreads(2);
        opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
        eng->session.reset(new Ort::Session(*eng->env, modelData.data(), modelData.size(), opts));
    } catch (const Ort::Exception& e) {
        SetVisionError(std::string("FishDetInit: onnxruntime load failed: ") + e.what());
        return VISION_ERR_MODEL_LOAD;
    } catch (...) {
        SetVisionError("FishDetInit: onnxruntime load failed");
        return VISION_ERR_MODEL_LOAD;
    }

    // 读取输入尺寸（动态维度 -1 时用默认/调用方指定值）
    int64_t inC = 3, inH = -1, inW = -1;
    try {
        auto info = eng->session->GetInputTypeInfo(0).GetTensorTypeAndShapeInfo();
        auto shape = info.GetShape();
        if (shape.size() >= 4) {
            inC = shape[1];
            inH = shape[2];
            inW = shape[3];
        }
    } catch (...) {}

    if (inputSize > 0) {
        eng->inputSize = inputSize;
    } else if (inH > 0 && inW > 0) {
        // 非方形输入取较大边做 letterbox 方形
        eng->inputSize = (int)std::max(inH, inW);
    } else {
        eng->inputSize = 640;
    }
    if (inC > 0 && inC != 3) {
        SetVisionError("FishDetInit: model input channels != 3");
        return VISION_ERR_MODEL_LOAD;
    }

    // 读取输出形状, 确定 v5/v8 布局与类别数
    try {
        auto info = eng->session->GetOutputTypeInfo(0).GetTensorTypeAndShapeInfo();
        auto shape = info.GetShape();
        if (shape.size() >= 2) {
            int64_t a = shape[shape.size() - 2];
            int64_t b = shape[shape.size() - 1];
            int64_t channels = std::max(a, b);   // 通道数 = 4(+obj)+nc, 必小于框数
            if (numClasses > 0) {
                eng->numClasses = numClasses;
                eng->hasObj = (channels == (int64_t)numClasses + 5);
            } else {
                eng->hasObj = false;
                eng->numClasses = (int)(channels - 4);
                if (eng->numClasses <= 0) {
                    eng->hasObj = true;
                    eng->numClasses = (int)(channels - 5);
                }
            }
            if (eng->numClasses <= 0) {
                SetVisionError("FishDetInit: cannot determine class count from output shape");
                return VISION_ERR_MODEL_LOAD;
            }
        } else if (numClasses > 0) {
            eng->numClasses = numClasses;
        } else {
            eng->numClasses = 1;   // 输出动态时默认单类
        }
    } catch (...) {
        if (numClasses > 0) eng->numClasses = numClasses;
    }

    std::atomic_store(g_detEngine,
                      std::shared_ptr<const DetEngine>(std::move(eng)));
    return VISION_OK;
}

VISION_API void FishDetShutdown(void) {
    std::lock_guard<std::mutex> lock(g_detInitMutex);
    std::atomic_store(g_detEngine, std::shared_ptr<const DetEngine>());
}

VISION_API int FishDetIsReady(void) {
    return DetEngineSnapshot() ? 1 : 0;
}

// NMS 前的中间框（letterbox 坐标）
struct DetBox {
    float x1, y1, x2, y2;
    float conf;
    int   cls;
};

static float BoxIoU(const DetBox& a, const DetBox& b) {
    float xx1 = std::max(a.x1, b.x1), yy1 = std::max(a.y1, b.y1);
    float xx2 = std::min(a.x2, b.x2), yy2 = std::min(a.y2, b.y2);
    float iw = std::max(0.f, xx2 - xx1), ih = std::max(0.f, yy2 - yy1);
    float inter = iw * ih;
    if (inter <= 0.f) return 0.f;
    float ua = (a.x2 - a.x1) * (a.y2 - a.y1) + (b.x2 - b.x1) * (b.y2 - b.y1);
    return inter / std::max(ua - inter, 1e-9f);
}

// 检测核心（原图 BGR 输入; confMilli/iouMilli 为千分位整数, 350=0.350）
static int DetectCore(const cv::Mat& bgr,
                      int confMilli, int iouMilli,
                      FishDetResult* results, int maxResults, int* outCount) {
    auto eng = DetEngineSnapshot();
    if (!eng) {
        SetVisionError("FishDet: not initialized (call FishDetInit first)");
        return VISION_ERR_NOT_INITIALIZED;
    }
    if (bgr.empty()) {
        SetVisionError("FishDet: empty input image");
        return VISION_ERR_DECODE;
    }
    const float confThreshold = std::min(1000.f, std::max(0.f, confMilli / 1000.f));
    const float iouThreshold = std::min(1000.f, std::max(0.f, iouMilli / 1000.f));

    // ---- letterbox 预处理 ----
    const int S = eng->inputSize;
    const int iw = bgr.cols, ih = bgr.rows;
    const float scale = std::min((float)S / iw, (float)S / ih);
    const int rw = std::max(1, cvRound(iw * scale));
    const int rh = std::max(1, cvRound(ih * scale));
    const int padX = (S - rw) / 2;
    const int padY = (S - rh) / 2;

    cv::Mat canvas(S, S, CV_8UC3, cv::Scalar(114, 114, 114));
    cv::Mat resized;
    cv::resize(bgr, resized, cv::Size(rw, rh), 0, 0, cv::INTER_LINEAR);
    resized.copyTo(canvas(cv::Rect(padX, padY, rw, rh)));

    // blobFromImage: BGR→RGB + /255 + NCHW 一次完成
    cv::Mat blob;
    try {
        cv::dnn::blobFromImage(canvas, blob, 1.0 / 255.0, cv::Size(S, S),
                               cv::Scalar(0, 0, 0), /*swapRB*/ true, /*crop*/ false,
                               CV_32F);
    } catch (const cv::Exception& e) {
        SetVisionError(std::string("FishDet: blobFromImage failed: ") + e.what());
        return VISION_ERR_INFER;
    }

    // ---- 推理 ----
    std::vector<DetBox> boxes;
    try {
        Ort::AllocatorWithDefaultOptions allocator;
        auto inputName = eng->session->GetInputNameAllocated(0, allocator);
        const char* inputNames[] = {inputName.get()};
        auto outputName = eng->session->GetOutputNameAllocated(0, allocator);
        const char* outputNames[] = {outputName.get()};

        std::vector<int64_t> inShape = {1, 3, S, S};
        Ort::MemoryInfo memInfo = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        Ort::Value tensor = Ort::Value::CreateTensor<float>(
                memInfo, blob.ptr<float>(), (size_t)blob.total(),
                inShape.data(), inShape.size());

        auto outputs = eng->session->Run(Ort::RunOptions{nullptr},
                                         inputNames, &tensor, 1,
                                         outputNames, 1);
        if (outputs.empty()) {
            SetVisionError("FishDet: empty model output");
            return VISION_ERR_INFER;
        }

        // ---- 解码输出: [1,C,N]（通道优先）或 [1,N,C]（框优先）----
        auto shapeInfo = outputs[0].GetTensorTypeAndShapeInfo();
        auto shape = shapeInfo.GetShape();
        const float* out = outputs[0].GetTensorData<float>();
        if (shape.size() < 2) {
            SetVisionError("FishDet: unexpected output rank");
            return VISION_ERR_INFER;
        }
        const int64_t dimA = shape[shape.size() - 2];
        const int64_t dimB = shape[shape.size() - 1];
        const bool transposed = (dimA > dimB);              // 通道维更大 → 通道优先
        const int64_t C = transposed ? dimA : dimB;         // 通道数
        const int64_t N = transposed ? dimB : dimA;         // 框数
        if (C < 5 || N <= 0) {
            SetVisionError("FishDet: invalid output shape");
            return VISION_ERR_INFER;
        }

        const int scoreOff = eng->hasObj ? 5 : 4;           // 类别分起始通道
        const int nCls = std::min(eng->numClasses, (int)(C - scoreOff));
        if (nCls <= 0) {
            SetVisionError("FishDet: class count mismatch with output channels");
            return VISION_ERR_INFER;
        }

        boxes.reserve(256);
        for (int64_t n = 0; n < N; n++) {
            // 取第 n 个框的 4 个坐标 + 各类别得分
            const float cx  = transposed ? out[0 * N + n] : out[n * C + 0];
            const float cy  = transposed ? out[1 * N + n] : out[n * C + 1];
            const float bw  = transposed ? out[2 * N + n] : out[n * C + 2];
            const float bh  = transposed ? out[3 * N + n] : out[n * C + 3];

            // 类别 argmax
            float best = 0.f;
            int   bestCls = 0;
            for (int c = 0; c < nCls; c++) {
                const float sc = transposed
                                 ? out[(scoreOff + c) * N + n]
                                 : out[n * C + scoreOff + c];
                if (sc > best) { best = sc; bestCls = c; }
            }
            float conf = best;
            if (eng->hasObj) {
                const float obj = transposed ? out[4 * N + n] : out[n * C + 4];
                conf = obj * best;
            }
            if (conf < confThreshold) continue;

            DetBox b;
            b.x1 = cx - bw / 2; b.y1 = cy - bh / 2;
            b.x2 = cx + bw / 2; b.y2 = cy + bh / 2;
            b.conf = conf;
            b.cls = bestCls;
            boxes.push_back(b);
        }
    } catch (const Ort::Exception& e) {
        SetVisionError(std::string("FishDet: inference failed: ") + e.what());
        return VISION_ERR_INFER;
    }

    // ---- NMS（置信度降序贪心）----
    std::sort(boxes.begin(), boxes.end(),
              [](const DetBox& a, const DetBox& b) { return a.conf > b.conf; });
    std::vector<DetBox> kept;
    kept.reserve(boxes.size());
    for (size_t i = 0; i < boxes.size(); i++) {
        bool suppressed = false;
        for (size_t j = 0; j < kept.size(); j++) {
            if (BoxIoU(boxes[i], kept[j]) > iouThreshold) { suppressed = true; break; }
        }
        if (!suppressed) kept.push_back(boxes[i]);
    }

    // ---- letterbox 坐标 → 原图坐标, 填充结果 ----
    int count = (int)std::min<size_t>(kept.size(), (size_t)std::max(0, maxResults));
    for (int i = 0; i < count; i++) {
        const DetBox& b = kept[i];
        const float ox1 = (b.x1 - padX) / scale;
        const float oy1 = (b.y1 - padY) / scale;
        const float ox2 = (b.x2 - padX) / scale;
        const float oy2 = (b.y2 - padY) / scale;
        results[i].centerX = (ox1 + ox2) / 2;
        results[i].centerY = (oy1 + oy2) / 2;
        results[i].width = std::max(0.f, ox2 - ox1);
        results[i].height = std::max(0.f, oy2 - oy1);
        results[i].confidence = b.conf;
        results[i].classId = b.cls;
        results[i].reserved = 0;
    }
    if (outCount) *outCount = count;
    return count;
}

VISION_API int FishDetFromBGRA(
        const uint8_t* bgraPixels, int width, int height,
        int confMilli, int iouMilli,
        FishDetResult* results, int maxResults, int* outCount) {
    SetVisionError("");
    if (outCount) *outCount = 0;
    if (!bgraPixels || width <= 0 || height <= 0) {
        SetVisionError("FishDetFromBGRA: invalid pixel buffer");
        return VISION_ERR_INVALID_PARAM;
    }
    if (!results || maxResults <= 0 || !outCount) {
        SetVisionError("FishDetFromBGRA: output buffer is null or too small");
        return VISION_ERR_INVALID_PARAM;
    }
    cv::Mat bgr = MatFromBGRA(bgraPixels, width, height);
    if (bgr.empty()) {
        SetVisionError("FishDetFromBGRA: failed to build Mat from BGRA");
        return VISION_ERR_DECODE;
    }
    return DetectCore(bgr, confMilli, iouMilli, results, maxResults, outCount);
}

VISION_API int FishDetFromBytes(
        const uint8_t* imageBytes, int imageSize,
        int confMilli, int iouMilli,
        FishDetResult* results, int maxResults, int* outCount) {
    SetVisionError("");
    if (outCount) *outCount = 0;
    if (!imageBytes || imageSize <= 0) {
        SetVisionError("FishDetFromBytes: invalid image bytes");
        return VISION_ERR_INVALID_PARAM;
    }
    if (!results || maxResults <= 0 || !outCount) {
        SetVisionError("FishDetFromBytes: output buffer is null or too small");
        return VISION_ERR_INVALID_PARAM;
    }
    cv::Mat bgr = DecodeFromMemory(imageBytes, imageSize);
    if (bgr.empty()) {
        SetVisionError("FishDetFromBytes: image decode failed");
        return VISION_ERR_DECODE;
    }
    return DetectCore(bgr, confMilli, iouMilli, results, maxResults, outCount);
}

// ================================================================
//  2. HSV 色彩特征连通域
// ================================================================

static int BlobCore(const cv::Mat& bgr,
                    int regionX, int regionY, int regionW, int regionH,
                    int hMin, int hMax, int sMin, int sMax, int vMin, int vMax,
                    int minArea,
                    HsvBlob* blobs, int maxBlobs, int* outCount) {
    cv::Mat roi;
    if (!CropRegion(bgr, regionX, regionY, regionW, regionH, roi)) {
        if (outCount) *outCount = 0;
        return VISION_ERR_INVALID_PARAM;
    }

    cv::Mat hsv;
    cv::cvtColor(roi, hsv, cv::COLOR_BGR2HSV);
    cv::Mat mask = BuildHsvMask(hsv, hMin, hMax, sMin, sMax, vMin, vMax);

    std::vector<std::vector<cv::Point>> contours;
    try {
        cv::findContours(mask, contours, cv::RETR_EXTERNAL, cv::CHAIN_APPROX_SIMPLE);
    } catch (const cv::Exception& e) {
        SetVisionError(std::string("FindColorBlobHSV: findContours failed: ") + e.what());
        return VISION_ERR_INFER;
    }

    // (轮廓索引, 面积) 过滤后按面积降序输出
    struct Item {
        size_t idx;
        double area;
    };
    std::vector<Item> items;
    items.reserve(contours.size());
    for (size_t i = 0; i < contours.size(); i++) {
        double area = cv::contourArea(contours[i]);
        if (area < minArea) continue;
        items.push_back({i, area});
    }
    std::sort(items.begin(), items.end(),
              [](const Item& a, const Item& b) { return a.area > b.area; });

    int count = (int)std::min<size_t>(items.size(), (size_t)std::max(0, maxBlobs));
    for (int i = 0; i < count; i++) {
        const auto& cnt = contours[items[i].idx];
        const double area = items[i].area;
        cv::Rect box = cv::boundingRect(cnt);
        cv::Moments m = cv::moments(cnt);

        // 轮廓内像素精确均值: box 内重描该轮廓（offset 平移到 box 原点）
        cv::Mat cntMask = cv::Mat::zeros(box.height, box.width, CV_8UC1);
        std::vector<std::vector<cv::Point>> one{cnt};
        cv::drawContours(cntMask, one, 0, 255, cv::FILLED, cv::LINE_8,
                         cv::noArray(), INT_MAX, -box.tl());
        cv::Scalar mean = cv::mean(hsv(box), cntMask);

        blobs[i].centerX = (int)(m.m10 / std::max(m.m00, 1e-9) + 0.5) + regionX;
        blobs[i].centerY = (int)(m.m01 / std::max(m.m00, 1e-9) + 0.5) + regionY;
        blobs[i].area = (int)(area + 0.5);
        blobs[i].boundX = box.x + regionX;
        blobs[i].boundY = box.y + regionY;
        blobs[i].boundW = box.width;
        blobs[i].boundH = box.height;
        blobs[i].meanH = (int)(mean[0] + 0.5);
        blobs[i].meanS = (int)(mean[1] + 0.5);
        blobs[i].meanV = (int)(mean[2] + 0.5);
        blobs[i].reserved = 0;
    }
    if (outCount) *outCount = count;
    return count;
}

VISION_API int FindColorBlobHSV(
        const uint8_t* bgraPixels, int width, int height,
        int regionX, int regionY, int regionW, int regionH,
        int hMin, int hMax, int sMin, int sMax, int vMin, int vMax,
        int minArea,
        HsvBlob* blobs, int maxBlobs, int* outCount) {
    SetVisionError("");
    if (outCount) *outCount = 0;
    if (!bgraPixels || width <= 0 || height <= 0) {
        SetVisionError("FindColorBlobHSV: invalid pixel buffer");
        return VISION_ERR_INVALID_PARAM;
    }
    if (!blobs || maxBlobs <= 0 || !outCount) {
        SetVisionError("FindColorBlobHSV: output buffer is null or too small");
        return VISION_ERR_INVALID_PARAM;
    }
    cv::Mat bgr = MatFromBGRA(bgraPixels, width, height);
    if (bgr.empty()) {
        SetVisionError("FindColorBlobHSV: failed to build Mat from BGRA");
        return VISION_ERR_DECODE;
    }
    return BlobCore(bgr, regionX, regionY, regionW, regionH,
                    hMin, hMax, sMin, sMax, vMin, vMax,
                    minArea, blobs, maxBlobs, outCount);
}

VISION_API int FindColorBlobHSVFromBytes(
        const uint8_t* imageBytes, int imageSize,
        int regionX, int regionY, int regionW, int regionH,
        int hMin, int hMax, int sMin, int sMax, int vMin, int vMax,
        int minArea,
        HsvBlob* blobs, int maxBlobs, int* outCount) {
    SetVisionError("");
    if (outCount) *outCount = 0;
    if (!imageBytes || imageSize <= 0) {
        SetVisionError("FindColorBlobHSVFromBytes: invalid image bytes");
        return VISION_ERR_INVALID_PARAM;
    }
    if (!blobs || maxBlobs <= 0 || !outCount) {
        SetVisionError("FindColorBlobHSVFromBytes: output buffer is null or too small");
        return VISION_ERR_INVALID_PARAM;
    }
    cv::Mat bgr = DecodeFromMemory(imageBytes, imageSize);
    if (bgr.empty()) {
        SetVisionError("FindColorBlobHSVFromBytes: image decode failed");
        return VISION_ERR_DECODE;
    }
    return BlobCore(bgr, regionX, regionY, regionW, regionH,
                    hMin, hMax, sMin, sMax, vMin, vMax,
                    minArea, blobs, maxBlobs, outCount);
}

// ================================================================
//  3. 轮廓形态学筛选
// ================================================================

// 形状度量阈值统一千分位整数（350 = 0.350, 0 = 不限）
static int ShapeCore(const cv::Mat& bgr,
                     int regionX, int regionY, int regionW, int regionH,
                     int hMin, int hMax, int sMin, int sMax, int vMin, int vMax,
                     int closeKernel, int minArea, int maxArea,
                     int minCircularityM, int minSolidityM, int minExtentM,
                     int aspectMinM, int aspectMaxM,
                     ShapeInfo* shapes, int maxShapes, int* outCount) {
    const double minCircularity = minCircularityM / 1000.0;
    const double minSolidity = minSolidityM / 1000.0;
    const double minExtent = minExtentM / 1000.0;
    const double aspectMin = aspectMinM / 1000.0;
    const double aspectMax = aspectMaxM / 1000.0;
    cv::Mat roi;
    if (!CropRegion(bgr, regionX, regionY, regionW, regionH, roi)) {
        if (outCount) *outCount = 0;
        return VISION_ERR_INVALID_PARAM;
    }

    cv::Mat hsv;
    cv::cvtColor(roi, hsv, cv::COLOR_BGR2HSV);
    cv::Mat mask = BuildHsvMask(hsv, hMin, hMax, sMin, sMax, vMin, vMax);
    mask = MorphClose(mask, closeKernel);

    std::vector<std::vector<cv::Point>> contours;
    try {
        cv::findContours(mask, contours, cv::RETR_EXTERNAL, cv::CHAIN_APPROX_SIMPLE);
    } catch (const cv::Exception& e) {
        SetVisionError(std::string("FindShapeFiltered: findContours failed: ") + e.what());
        return VISION_ERR_INFER;
    }

    struct Measured {
        double area;
        cv::Rect box;
        double mx, my;
        double circularity, solidity, extent, aspect;
    };
    std::vector<Measured> out;
    out.reserve(contours.size());

    for (auto& cnt : contours) {
        double area = cv::contourArea(cnt);
        if (area < minArea) continue;
        if (maxArea > 0 && area > maxArea) continue;

        cv::Rect box = cv::boundingRect(cnt);
        double boxArea = (double)box.width * box.height;
        if (boxArea <= 0) continue;

        // 形状度量
        double perimeter = cv::arcLength(cnt, true);
        double circularity = (perimeter > 0)
                             ? 4.0 * CV_PI * area / (perimeter * perimeter)
                             : 0.0;
        double hullArea = 0.0;
        if (minSolidity > 0) {
            std::vector<cv::Point> hull;
            cv::convexHull(cnt, hull);
            hullArea = cv::contourArea(hull);
        }
        double solidity = (hullArea > 0) ? area / hullArea : 1.0;
        double extent = area / boxArea;
        double aspect = (double)box.width / (double)box.height;

        if (circularity < minCircularity) continue;
        if (minSolidity > 0 && solidity < minSolidity) continue;
        if (extent < minExtent) continue;
        if (aspectMin > 0 && aspect < aspectMin) continue;
        if (aspectMax > 0 && aspect > aspectMax) continue;

        cv::Moments m = cv::moments(cnt);
        out.push_back({area, box,
                       m.m10 / std::max(m.m00, 1e-9),
                       m.m01 / std::max(m.m00, 1e-9),
                       circularity, solidity, extent, aspect});
    }

    // 按面积降序输出（大目标优先, 鱼影筛选场景: 最近的鱼最大）
    std::sort(out.begin(), out.end(),
              [](const Measured& a, const Measured& b) { return a.area > b.area; });

    int count = (int)std::min<size_t>(out.size(), (size_t)std::max(0, maxShapes));
    for (int i = 0; i < count; i++) {
        const Measured& it = out[i];
        shapes[i].centerX = (int)(it.mx + 0.5) + regionX;
        shapes[i].centerY = (int)(it.my + 0.5) + regionY;
        shapes[i].area = (int)(it.area + 0.5);
        shapes[i].boundX = it.box.x + regionX;
        shapes[i].boundY = it.box.y + regionY;
        shapes[i].boundW = it.box.width;
        shapes[i].boundH = it.box.height;
        shapes[i].circularity = (float)it.circularity;
        shapes[i].solidity = (float)it.solidity;
        shapes[i].extent = (float)it.extent;
        shapes[i].aspect = (float)it.aspect;
        shapes[i].reserved[0] = 0;
        shapes[i].reserved[1] = 0;
    }
    if (outCount) *outCount = count;
    return count;
}

VISION_API int FindShapeFiltered(
        const uint8_t* bgraPixels, int width, int height,
        int regionX, int regionY, int regionW, int regionH,
        int hMin, int hMax, int sMin, int sMax, int vMin, int vMax,
        int closeKernel, int minArea, int maxArea,
        int minCircularityM, int minSolidityM, int minExtentM,
        int aspectMinM, int aspectMaxM,
        ShapeInfo* shapes, int maxShapes, int* outCount) {
    SetVisionError("");
    if (outCount) *outCount = 0;
    if (!bgraPixels || width <= 0 || height <= 0) {
        SetVisionError("FindShapeFiltered: invalid pixel buffer");
        return VISION_ERR_INVALID_PARAM;
    }
    if (!shapes || maxShapes <= 0 || !outCount) {
        SetVisionError("FindShapeFiltered: output buffer is null or too small");
        return VISION_ERR_INVALID_PARAM;
    }
    cv::Mat bgr = MatFromBGRA(bgraPixels, width, height);
    if (bgr.empty()) {
        SetVisionError("FindShapeFiltered: failed to build Mat from BGRA");
        return VISION_ERR_DECODE;
    }
    return ShapeCore(bgr, regionX, regionY, regionW, regionH,
                     hMin, hMax, sMin, sMax, vMin, vMax,
                     closeKernel, minArea, maxArea,
                     minCircularityM, minSolidityM, minExtentM,
                     aspectMinM, aspectMaxM, shapes, maxShapes, outCount);
}

VISION_API int FindShapeFilteredFromBytes(
        const uint8_t* imageBytes, int imageSize,
        int regionX, int regionY, int regionW, int regionH,
        int hMin, int hMax, int sMin, int sMax, int vMin, int vMax,
        int closeKernel, int minArea, int maxArea,
        int minCircularityM, int minSolidityM, int minExtentM,
        int aspectMinM, int aspectMaxM,
        ShapeInfo* shapes, int maxShapes, int* outCount) {
    SetVisionError("");
    if (outCount) *outCount = 0;
    if (!imageBytes || imageSize <= 0) {
        SetVisionError("FindShapeFilteredFromBytes: invalid image bytes");
        return VISION_ERR_INVALID_PARAM;
    }
    if (!shapes || maxShapes <= 0 || !outCount) {
        SetVisionError("FindShapeFilteredFromBytes: output buffer is null or too small");
        return VISION_ERR_INVALID_PARAM;
    }
    cv::Mat bgr = DecodeFromMemory(imageBytes, imageSize);
    if (bgr.empty()) {
        SetVisionError("FindShapeFilteredFromBytes: image decode failed");
        return VISION_ERR_DECODE;
    }
    return ShapeCore(bgr, regionX, regionY, regionW, regionH,
                     hMin, hMax, sMin, sMax, vMin, vMax,
                     closeKernel, minArea, maxArea,
                     minCircularityM, minSolidityM, minExtentM,
                     aspectMinM, aspectMaxM, shapes, maxShapes, outCount);
}

// ================================================================
//  4. 张力环跟踪
// ================================================================

static int RingCore(const cv::Mat& bgr,
                    int regionX, int regionY, int regionW, int regionH,
                    int hMin, int hMax, int sMin, int sMax, int vMin, int vMax,
                    int closeKernel, int minArea,
                    TensionRingInfo* outRing) {
    cv::Mat roi;
    if (!CropRegion(bgr, regionX, regionY, regionW, regionH, roi)) {
        return VISION_ERR_INVALID_PARAM;
    }

    cv::Mat hsv;
    cv::cvtColor(roi, hsv, cv::COLOR_BGR2HSV);
    cv::Mat mask = BuildHsvMask(hsv, hMin, hMax, sMin, sMax, vMin, vMax);
    mask = MorphClose(mask, closeKernel);

    std::vector<std::vector<cv::Point>> contours;
    try {
        cv::findContours(mask, contours, cv::RETR_EXTERNAL, cv::CHAIN_APPROX_SIMPLE);
    } catch (const cv::Exception& e) {
        SetVisionError(std::string("TensionRing: findContours failed: ") + e.what());
        return VISION_ERR_INFER;
    }

    // 最大轮廓 = 张力环本体（环形/弧形指示器）
    size_t best = 0;
    double bestArea = 0;
    for (size_t i = 0; i < contours.size(); i++) {
        double area = cv::contourArea(contours[i]);
        if (area > bestArea) { bestArea = area; best = i; }
    }
    if (contours.empty() || bestArea < (double)minArea) return 0;   // 无环

    const std::vector<cv::Point>& cnt = contours[best];

    // 环心/半径: 最小外接圆
    cv::Point2f ringCenter;
    float radius = 0;
    cv::minEnclosingCircle(cnt, ringCenter, radius);
    if (radius < 2) return 0;

    // 质心: 张力弧的质心相对环心的方向即张力峰值方向
    cv::Moments m = cv::moments(cnt);
    double mx = m.m10 / std::max(m.m00, 1e-9);
    double my = m.m01 / std::max(m.m00, 1e-9);

    // 填充占比: mask 面积 / 圆盘面积（环盘被张力弧占据的程度）
    float diskArea = (float)CV_PI * radius * radius;
    float fillRatio = diskArea > 0 ? (float)bestArea / diskArea : 0.f;

    // 张力方向角: 质心 → 环心的向量角, 0=右, 90=下, 顺时针屏幕坐标系
    float angleDeg = 0;
    double dx = mx - ringCenter.x;
    double dy = my - ringCenter.y;
    if (dx * dx + dy * dy > 1e-6) {
        angleDeg = (float)(std::atan2(dy, dx) * 180.0 / CV_PI);
        if (angleDeg < 0) angleDeg += 360.f;
    }

    outRing->centerX = ringCenter.x + regionX;
    outRing->centerY = ringCenter.y + regionY;
    outRing->radius = radius;
    outRing->fillRatio = std::min(fillRatio, 1.5f);   // 允许略超 1（弧外扩）
    outRing->angleDeg = angleDeg;
    outRing->area = (int)(bestArea + 0.5);
    outRing->reserved[0] = outRing->reserved[1] = outRing->reserved[2] = 0;
    return 1;
}

VISION_API int TensionRingFromBGRA(
        const uint8_t* bgraPixels, int width, int height,
        int regionX, int regionY, int regionW, int regionH,
        int hMin, int hMax, int sMin, int sMax, int vMin, int vMax,
        int closeKernel, int minArea,
        TensionRingInfo* outRing) {
    SetVisionError("");
    if (!bgraPixels || width <= 0 || height <= 0) {
        SetVisionError("TensionRingFromBGRA: invalid pixel buffer");
        return VISION_ERR_INVALID_PARAM;
    }
    if (!outRing) {
        SetVisionError("TensionRingFromBGRA: outRing is null");
        return VISION_ERR_INVALID_PARAM;
    }
    cv::Mat bgr = MatFromBGRA(bgraPixels, width, height);
    if (bgr.empty()) {
        SetVisionError("TensionRingFromBGRA: failed to build Mat from BGRA");
        return VISION_ERR_DECODE;
    }
    return RingCore(bgr, regionX, regionY, regionW, regionH,
                    hMin, hMax, sMin, sMax, vMin, vMax,
                    closeKernel, minArea, outRing);
}

VISION_API int TensionRingFromBytes(
        const uint8_t* imageBytes, int imageSize,
        int regionX, int regionY, int regionW, int regionH,
        int hMin, int hMax, int sMin, int sMax, int vMin, int vMax,
        int closeKernel, int minArea,
        TensionRingInfo* outRing) {
    SetVisionError("");
    if (!imageBytes || imageSize <= 0) {
        SetVisionError("TensionRingFromBytes: invalid image bytes");
        return VISION_ERR_INVALID_PARAM;
    }
    if (!outRing) {
        SetVisionError("TensionRingFromBytes: outRing is null");
        return VISION_ERR_INVALID_PARAM;
    }
    cv::Mat bgr = DecodeFromMemory(imageBytes, imageSize);
    if (bgr.empty()) {
        SetVisionError("TensionRingFromBytes: image decode failed");
        return VISION_ERR_DECODE;
    }
    return RingCore(bgr, regionX, regionY, regionW, regionH,
                    hMin, hMax, sMin, sMax, vMin, vMax,
                    closeKernel, minArea, outRing);
}

VISION_API const char* VisionGetLastError(void) {
    return g_visionLastError.c_str();
}

// ================================================================
//  通用核心算法别名层
//  上面四个能力内核均为通用算法, 渔场命名只是参考 MaaPetit 的示例语境。
//  游戏语义完全由参数表达（HSV 区间 / 自训模型 / 形态阈值）, 换游戏零改码。
//  此处提供通用命名别名, 供通用视觉引擎直接调用（内部一字不差转发）。
// ================================================================

// 通用 YOONX 目标检测（任意自训模型: 鱼/怪/UI图标/血条/掉落物...）
VISION_API int DetInit(const char* modelPath, int numClasses, int inputSize) {
    return FishDetInit(modelPath, numClasses, inputSize);
}
VISION_API void DetShutdown(void) { FishDetShutdown(); }
VISION_API int DetIsReady(void) { return FishDetIsReady(); }
VISION_API int DetFromBGRA(
        const uint8_t* bgraPixels, int width, int height,
        int confMilli, int iouMilli,
        FishDetResult* results, int maxResults, int* outCount) {
    return FishDetFromBGRA(bgraPixels, width, height, confMilli, iouMilli,
                           results, maxResults, outCount);
}
VISION_API int DetFromBytes(
        const uint8_t* imageBytes, int imageSize,
        int confMilli, int iouMilli,
        FishDetResult* results, int maxResults, int* outCount) {
    return FishDetFromBytes(imageBytes, imageSize, confMilli, iouMilli,
                            results, maxResults, outCount);
}

// 通用圆形仪表盘/环跟踪（张力环/进度圈/罗盘/准星/血条圈/转盘指针...）
// 算法: HSV 掩码 → 最大轮廓 → minEnclosingCircle → 填充比 + 质心方向角
VISION_API int RingTrackFromBGRA(
        const uint8_t* bgraPixels, int width, int height,
        int regionX, int regionY, int regionW, int regionH,
        int hMin, int hMax, int sMin, int sMax, int vMin, int vMax,
        int closeKernel, int minArea,
        TensionRingInfo* outRing) {
    return TensionRingFromBGRA(bgraPixels, width, height,
                               regionX, regionY, regionW, regionH,
                               hMin, hMax, sMin, sMax, vMin, vMax,
                               closeKernel, minArea, outRing);
}
VISION_API int RingTrackFromBytes(
        const uint8_t* imageBytes, int imageSize,
        int regionX, int regionY, int regionW, int regionH,
        int hMin, int hMax, int sMin, int sMax, int vMin, int vMax,
        int closeKernel, int minArea,
        TensionRingInfo* outRing) {
    return TensionRingFromBytes(imageBytes, imageSize,
                                regionX, regionY, regionW, regionH,
                                hMin, hMax, sMin, sMax, vMin, vMax,
                                closeKernel, minArea, outRing);
}
