// ================================================================
//  ocr.cpp — PP-OCRv5 (PaddleOCR) 离线 OCR 实现
//
//  流水线: det(DBNet 文本检测) → cls(方向分类) → rec(CTC 识别)
//  模型: PP-OCRv5 mobile (简中/繁中/英文/数字/符号 混合识别)
//        以 RCDATA 资源嵌入 DLL，运行时从内存创建 OrtSession
//  参考实现: PaddleOCR 官方 C++ deploy (ocr_det/rec/cls)
// ================================================================

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#define OCR_OPS_EXPORTS
#include "ocr.h"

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


// ================================================================
//  全局状态
// ================================================================
// v2.0.0 线程安全改造:
//   引擎全部状态(Env/三个 Session/字典/输入尺寸)打包为不可变的 OcrEngine,
//   经 shared_ptr 原子发布。推理入口先原子快照, 全程使用局部引用 —
//   OcrShutdown 原子置空后, 旧引擎由最后一个正在推理的线程自动释放,
//   消除 "Shutdown 与推理并发 → session 悬空" 的 use-after-free。
//   onnxruntime Session::Run 本身线程安全, 快照后无需任何大锁,
//   多线程可真正并行推理(旧版 g_ocrRunMutex 大锁串行化的伪并发已移除)。
struct OcrEngine {
    // 声明顺序即析构逆序: env 必须比 sessions 后析构 → 声明在最前
    std::unique_ptr<Ort::Env>         env;
    std::unique_ptr<Ort::Session>     det;
    std::unique_ptr<Ort::Session>     rec;
    std::unique_ptr<Ort::Session>     cls;
    std::vector<std::string>          dict;      // 识别字典 (init 后只读)
    int recInputH = 48;                          // rec 输入高度 (init 后只读)
    int clsInputH = 48;                          // cls 输入高 (init 后只读)
    int clsInputW = 192;                         // cls 输入宽 (init 后只读)
};

static std::mutex g_ocrInitMutex;                          // 仅串行化 Init/Shutdown
// 引擎槽故意用 new 出的指针且永不析构: DLL 卸载/进程退出时静态析构发生在
// loader lock (DllMain) 上下文, 析构 onnxruntime Env/Session 需 join 其内部
// 线程池 → loader lock 死锁 (FreeLibrary 挂死)。槽本身泄漏无成本, 引擎内存
// 进程退出由 OS 回收; 显式 OcrShutdown 仍在调用方线程安全释放引擎。
static std::shared_ptr<const OcrEngine>* g_ocrEngine = new std::shared_ptr<const OcrEngine>();
static HMODULE g_ocrModule = nullptr;   // 本 DLL 模块句柄(资源定位)

// det 调试统计 (v2.0.0: 由 RunDetection 写入调用方局部结构, 不再共享全局)
struct OcrDetDebug {
    float maxPred = 0;
    int   contours = 0;
    int   boxes = 0;
};

// 错误存储: thread_local, 并发调用互不覆盖 (同 FindImageGetLastError 约定)
static thread_local std::string g_ocrLastError;

static void SetOcrError(const std::string& msg) {
    g_ocrLastError = msg;
}

// 原子快照当前引擎 (可能为空 = 未初始化)
static std::shared_ptr<const OcrEngine> OcrEngineSnapshot() {
    return std::atomic_load(g_ocrEngine);
}
static int OcrError(int code, const std::string& msg) {
    SetOcrError(msg);
    return code;
}

// ================================================================
//  资源加载 — 从 DLL 内嵌 RCDATA 读模型/字典
// ================================================================
static bool LoadResourceBytes(int resId, std::vector<uint8_t>& out) {
    HRSRC hRes = FindResourceW(g_ocrModule, MAKEINTRESOURCEW(resId), MAKEINTRESOURCEW(10)/*RT_RCDATA*/);
    if (!hRes) { SetOcrError("FindResource failed: " + std::to_string(resId)); return false; }
    HGLOBAL hData = LoadResource(g_ocrModule, hRes);
    if (!hData) { SetOcrError("LoadResource failed"); return false; }
    void* ptr = LockResource(hData);
    DWORD size = SizeofResource(g_ocrModule, hRes);
    if (!ptr || size == 0) { SetOcrError("LockResource failed"); return false; }
    out.assign((const uint8_t*)ptr, (const uint8_t*)ptr + size);
    return true;
}

// 从内存创建 OrtSession
static Ort::Session* CreateSessionFromMemory(Ort::Env& env,
                                             const std::vector<uint8_t>& data) {
    Ort::SessionOptions opts;
    opts.SetIntraOpNumThreads(2);
    opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
    return new Ort::Session(env, data.data(), data.size(), opts);
}

// 读取模型输入 [C,H,W]（-1 视为动态，返回 false 表示读取失败）
static bool GetInputCHW(Ort::Session* session, int64_t& outC, int64_t& outH, int64_t& outW) {
    try {
        auto info = session->GetInputTypeInfo(0).GetTensorTypeAndShapeInfo();
        auto shape = info.GetShape();
        if (shape.size() >= 3) {
            outC = shape[shape.size() - 3];
            outH = shape[shape.size() - 2];
            outW = shape[shape.size() - 1];
            return true;
        }
    } catch (...) {}
    return false;
}

// 加载字典（每行一个 token）
static std::vector<std::string> LoadDictFromBytes(const std::vector<uint8_t>& data) {
    std::vector<std::string> dict;
    std::string text((const char*)data.data(), data.size());
    size_t start = 0;
    while (start <= text.size()) {
        size_t end = text.find('\n', start);
        std::string line = (end == std::string::npos)
            ? text.substr(start)
            : text.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) dict.push_back(line);
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return dict;
}

// ================================================================
//  初始化 / 释放
// ================================================================

int OcrInit(void) {
    // 注意: 初始化(加载OCR模型资源)不加解锁门禁 — 门禁在各OCR功能函数入口。
    // 若在此加 APG_CHECK_FEAT, Go端在解锁前调用 OcrInit 会被拒绝(-99),
    // 引擎保持空, 解锁后所有OCR调用报 "call OcrInit first"(时序耦合bug, 同WgcInit)。
    std::lock_guard<std::mutex> lock(g_ocrInitMutex);
    if (*g_ocrEngine) return OCR_OK;

    // 定位本 DLL 模块句柄（资源查找用）
    if (!g_ocrModule) {
        GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            (LPCWSTR)&OcrInit, &g_ocrModule);
    }
    if (!g_ocrModule) {
        return OcrError(OCR_ERR_NO_ENGINE, "Cannot locate DLL module handle");
    }

    std::vector<uint8_t> detData, recData, clsData, dictData;
    if (!LoadResourceBytes(101, detData)) return OcrError(OCR_ERR_NO_ENGINE, "det model resource missing");
    if (!LoadResourceBytes(102, recData)) return OcrError(OCR_ERR_NO_ENGINE, "rec model resource missing");
    if (!LoadResourceBytes(103, clsData)) return OcrError(OCR_ERR_NO_ENGINE, "cls model resource missing");
    if (!LoadResourceBytes(104, dictData)) return OcrError(OCR_ERR_NO_ENGINE, "dict resource missing");

    // 全部状态构建进新的 OcrEngine, 成功后一次性原子发布 —
    // 并发推理线程要么看到完整引擎, 要么看到空, 永无半初始化状态。
    auto eng = std::make_unique<OcrEngine>();
    try {
        eng->env.reset(new Ort::Env(ORT_LOGGING_LEVEL_WARNING, "ppocr_v5"));
        eng->det.reset(CreateSessionFromMemory(*eng->env, detData));
        eng->rec.reset(CreateSessionFromMemory(*eng->env, recData));
        eng->cls.reset(CreateSessionFromMemory(*eng->env, clsData));
    } catch (const Ort::Exception& e) {
        return OcrError(OCR_ERR_NO_ENGINE, std::string("onnxruntime init failed: ") + e.what());
    } catch (...) {
        return OcrError(OCR_ERR_NO_ENGINE, "onnxruntime init failed");
    }

    eng->dict = LoadDictFromBytes(dictData);
    if (eng->dict.empty()) {
        return OcrError(OCR_ERR_NO_ENGINE, "dict is empty");
    }

    // 读取模型声明的输入尺寸
    int64_t c = 3, h = 0, w = 0;
    if (GetInputCHW(eng->rec.get(), c, h, w) && h > 0) eng->recInputH = (int)h;
    if (GetInputCHW(eng->cls.get(), c, h, w)) {
        if (h > 0) eng->clsInputH = (int)h;
        if (w > 0) eng->clsInputW = (int)w;
    }

    std::atomic_store(g_ocrEngine,
                      std::shared_ptr<const OcrEngine>(std::move(eng)));
    return OCR_OK;
}

void OcrShutdown(void) {
    // 持 initMutex 防与 OcrInit 并发; 引擎指针原子置空 —
    // 正在推理的线程仍持有旧引擎的 shared_ptr, 引擎由其引用计数归零时安全释放。
    // (在调用方线程析构, 不经 loader lock, 无 FreeLibrary 死锁问题)
    std::lock_guard<std::mutex> lock(g_ocrInitMutex);
    std::atomic_store(g_ocrEngine, std::shared_ptr<const OcrEngine>());
}

int OcrIsSupported(void) {
    return OcrEngineSnapshot() ? 1 : 0;
}

// ================================================================
//  det: DBNet 文本检测
// ================================================================

// 四点排序: 左上/右上/右下/左下
static void Order4Points(cv::Point2f pts[4]) {
    // 按 x+y 最小=左上, 最大=右下; x-y 最大=右上, 最小=左下
    int tl = 0, br = 0, tr = 0, bl = 0;
    float minSum = 1e18f, maxSum = -1e18f, minDiff = 1e18f, maxDiff = -1e18f;
    for (int i = 0; i < 4; i++) {
        float sum = pts[i].x + pts[i].y;
        float diff = pts[i].x - pts[i].y;
        if (sum < minSum) { minSum = sum; tl = i; }
        if (sum > maxSum) { maxSum = sum; br = i; }
        if (diff > maxDiff) { maxDiff = diff; tr = i; }
        if (diff < minDiff) { minDiff = diff; bl = i; }
    }
    cv::Point2f ordered[4] = { pts[tl], pts[tr], pts[br], pts[bl] };
    memcpy(pts, ordered, sizeof(ordered));
}

// 轮廓 unclip: 近似为外扩的旋转矩形（文本检测框近似矩形，误差可忽略）
static bool UnclipContour(const std::vector<cv::Point>& contour, float unclipRatio,
                          cv::Point2f out[4]) {
    double area = cv::contourArea(contour);
    cv::RotatedRect rect = cv::minAreaRect(contour);
    float w = rect.size.width, h = rect.size.height;
    double perimeter = 2.0 * (w + h);
    if (area < 1.0 || perimeter < 2.0) return false;
    double distance = area * unclipRatio / perimeter;   // clipper offset 距离

    rect.size.width  = (float)(w + 2 * distance);
    rect.size.height = (float)(h + 2 * distance);
    if (rect.size.width < 2 || rect.size.height < 2) return false;

    cv::Point2f pts[4];
    rect.points(pts);
    Order4Points(pts);
    memcpy(out, pts, sizeof(cv::Point2f) * 4);
    return true;
}

// 框内概率图均值（box score 过滤）
static float BoxScoreFast(const cv::Mat& pred, const cv::Point2f box[4]) {
    // 包围盒内逐点 pointPolygonTest 求均值
    float minX = box[0].x, minY = box[0].y, maxX = box[0].x, maxY = box[0].y;
    for (int i = 1; i < 4; i++) {
        minX = std::min(minX, box[i].x); maxX = std::max(maxX, box[i].x);
        minY = std::min(minY, box[i].y); maxY = std::max(maxY, box[i].y);
    }
    minX = std::max(0.0f, minX); minY = std::max(0.0f, minY);
    maxX = std::min((float)pred.cols - 1, maxX);
    maxY = std::min((float)pred.rows - 1, maxY);
    if (maxX <= minX || maxY <= minY) return 0.f;

    std::vector<cv::Point2f> poly(box, box + 4);
    double sum = 0; int count = 0;
    for (int y = (int)minY; y <= (int)maxY; y++) {
        for (int x = (int)minX; x <= (int)maxX; x++) {
            if (cv::pointPolygonTest(poly, cv::Point2f((float)x, (float)y), false) >= 0) {
                sum += pred.at<float>(y, x);
                count++;
            }
        }
    }
    return count > 0 ? (float)(sum / count) : 0.f;
}

// det 推理: 返回原图坐标下的文本框列表
// v2.0.0: engine 由调用方传入(原子快照), 调试统计写入调用方局部结构 — 无共享可变状态
static bool RunDetection(const OcrEngine& eng,
                         const cv::Mat& bgrImg,
                         std::vector<std::vector<cv::Point2f>>& outBoxes,
                         OcrDetDebug* dbg) {
    // ---- 1. 预处理: 限制最长边 960, 补齐到 32 倍数 ----
    const int maxSide = 960;
    float ratio = 1.0f;
    int maxDim = std::max(bgrImg.cols, bgrImg.rows);
    if (maxDim > maxSide) ratio = (float)maxSide / maxDim;
    int rw = std::max(32, (int)std::round(bgrImg.cols * ratio));
    int rh = std::max(32, (int)std::round(bgrImg.rows * ratio));
    int pw = (rw + 31) / 32 * 32;
    int ph = (rh + 31) / 32 * 32;

    cv::Mat resized;
    cv::resize(bgrImg, resized, cv::Size(rw, rh));
    cv::Mat padded;
    cv::copyMakeBorder(resized, padded, 0, ph - rh, 0, pw - rw,
                       cv::BORDER_CONSTANT, cv::Scalar(0, 0, 0));

    // ---- 2. 归一化 (x - mean*255) / (std*255), BGR 通道顺序 ----
    const float meanV[3] = { 0.485f, 0.456f, 0.406f };
    const float stdV[3]  = { 0.229f, 0.224f, 0.225f };
    const int C = 3, H = padded.rows, W = padded.cols;
    std::vector<float> input((size_t)C * H * W);
    for (int y = 0; y < H; y++) {
        const cv::Vec3b* row = padded.ptr<cv::Vec3b>(y);
        for (int x = 0; x < W; x++) {
            for (int c = 0; c < 3; c++) {
                float v = (float)row[x][c];   // BGR
                input[((size_t)c * H + y) * W + x] = (v - meanV[c] * 255.f) / (stdV[c] * 255.f);
            }
        }
    }

    // ---- 3. 推理 ----
    std::vector<float> outputData;
    int64_t outH = 0, outW = 0;
    try {
        Ort::AllocatorWithDefaultOptions allocator;
        auto inputName = eng.det->GetInputNameAllocated(0, allocator);
        const char* inputNames[] = { inputName.get() };
        auto outputName = eng.det->GetOutputNameAllocated(0, allocator);
        const char* outputNames[] = { outputName.get() };

        std::vector<int64_t> inputShape = { 1, C, H, W };
        Ort::MemoryInfo memInfo = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        Ort::Value inputTensor = Ort::Value::CreateTensor<float>(
            memInfo, input.data(), input.size(),
            inputShape.data(), inputShape.size());

        auto outputs = eng.det->Run(Ort::RunOptions{ nullptr },
            inputNames, &inputTensor, 1, outputNames, 1);

        auto shapeInfo = outputs[0].GetTensorTypeAndShapeInfo();
        auto shape = shapeInfo.GetShape();          // [1,1,H,W]
        outH = shape[2]; outW = shape[3];
        const float* outPtr = outputs[0].GetTensorData<float>();
        outputData.assign(outPtr, outPtr + shapeInfo.GetElementCount());
    } catch (const Ort::Exception& e) {
        SetOcrError("det inference failed: " + std::string(e.what()));
        return false;
    }

    if (outH <= 0 || outW <= 0) { SetOcrError("det invalid output shape"); return false; }

    // ---- 4. 后处理: 阈值二值化 → 轮廓 → unclip → box score ----
    cv::Mat pred((int)outH, (int)outW, CV_32F, outputData.data());

    // 调试统计 (v2.0.0: 写入调用方局部结构, 并发安全)
    if (dbg) { dbg->maxPred = 0; dbg->contours = 0; dbg->boxes = 0; }
    float maxPred = 0;
    for (int i = 0; i < pred.rows * pred.cols; i++) {
        float v = ((const float*)pred.data)[i];
        if (v > maxPred) maxPred = v;
    }
    if (dbg) dbg->maxPred = maxPred;

    cv::Mat bitmap;
    cv::threshold(pred, bitmap, 0.3, 255.0, cv::THRESH_BINARY);
    bitmap.convertTo(bitmap, CV_8U);

    std::vector<std::vector<cv::Point>> contours;
    std::vector<cv::Vec4i> hierarchy;
    cv::findContours(bitmap, contours, hierarchy, cv::RETR_LIST, cv::CHAIN_APPROX_SIMPLE);
    if (dbg) dbg->contours = (int)contours.size();

    const float unclipRatio = 1.6f;
    const float boxScoreThresh = 0.5f;

    // 概率图 → 原图坐标的比例
    float scaleToOrig = 1.0f / ratio;   // pred 尺寸 ≈ padded 尺寸（同 resize 比例）

    for (auto& contour : contours) {
        if (contour.size() < 4) continue;
        if (cv::contourArea(contour) < 10.0) continue;

        // box score 在收缩轮廓(高概率区)上计算 — 先于 unclip（对齐 PaddleOCR 官方顺序）
        cv::Point2f rawBox[4];
        {
            cv::RotatedRect rr = cv::minAreaRect(contour);
            rr.points(rawBox);
            Order4Points(rawBox);
        }
        float boxScore = BoxScoreFast(pred, rawBox);
        if (boxScore < boxScoreThresh) continue;

        // unclip 外扩
        cv::Point2f box[4];
        if (!UnclipContour(contour, unclipRatio, box)) continue;

        // 映射回原图坐标并裁剪到边界
        std::vector<cv::Point2f> origBox(4);
        for (int i = 0; i < 4; i++) {
            float ox = box[i].x * scaleToOrig;
            float oy = box[i].y * scaleToOrig;
            origBox[i] = cv::Point2f(
                std::min(std::max(ox, 0.f), (float)bgrImg.cols - 1),
                std::min(std::max(oy, 0.f), (float)bgrImg.rows - 1));
        }
        outBoxes.push_back(origBox);
    }
    if (dbg) dbg->boxes = (int)outBoxes.size();

    // 阅读顺序排序: 先按 y，再按 x
    std::sort(outBoxes.begin(), outBoxes.end(),
        [](const std::vector<cv::Point2f>& a, const std::vector<cv::Point2f>& b) {
            float ya = (a[0].y + a[2].y) / 2, yb = (b[0].y + b[2].y) / 2;
            float ha = std::abs(a[2].y - a[0].y), hb = std::abs(b[2].y - b[0].y);
            float tol = std::max(ha, hb) * 0.5f;
            if (std::abs(ya - yb) > tol) return ya < yb;
            return a[0].x < b[0].x;
        });
    return true;
}

// ================================================================
//  透视校正裁剪: 四点框 → 水平矩形图像
// ================================================================
static cv::Mat CropQuad(const cv::Mat& src, const std::vector<cv::Point2f>& box) {
    float wTop    = cv::norm(box[0] - box[1]);
    float wBottom = cv::norm(box[3] - box[2]);
    float hLeft   = cv::norm(box[0] - box[3]);
    float hRight  = cv::norm(box[1] - box[2]);
    int dstW = std::max(1, (int)std::round(std::max(wTop, wBottom)));
    int dstH = std::max(1, (int)std::round(std::max(hLeft, hRight)));

    cv::Point2f srcPts[4] = { box[0], box[1], box[2], box[3] };
    cv::Point2f dstPts[4] = {
        cv::Point2f(0, 0), cv::Point2f((float)dstW - 1, 0),
        cv::Point2f((float)dstW - 1, (float)dstH - 1), cv::Point2f(0, (float)dstH - 1)
    };
    cv::Mat M = cv::getPerspectiveTransform(srcPts, dstPts);
    cv::Mat out;
    cv::warpPerspective(src, out, M, cv::Size(dstW, dstH));
    return out;
}

// ================================================================
//  cls: 文本行方向分类（2 类: 0° / 180°）
// ================================================================
static bool NeedRotate180(const OcrEngine& eng, const cv::Mat& lineImg) {
    if (!eng.cls) return false;
    const int H = eng.clsInputH, W = eng.clsInputW;

    // 保持比例缩放到 H，宽度不足右侧补 0，超宽则拉伸
    cv::Mat resized;
    int targetW = (int)std::round((float)lineImg.cols * H / std::max(1, lineImg.rows));
    if (targetW < 4) targetW = 4;
    if (targetW <= W) {
        cv::resize(lineImg, resized, cv::Size(targetW, H));
        cv::copyMakeBorder(resized, resized, 0, 0, 0, W - targetW,
                           cv::BORDER_CONSTANT, cv::Scalar(0, 0, 0));
    } else {
        cv::resize(lineImg, resized, cv::Size(W, H));
    }

    // 归一化 (x/255 - 0.5)/0.5
    std::vector<float> input((size_t)3 * H * W);
    for (int y = 0; y < H; y++) {
        const cv::Vec3b* row = resized.ptr<cv::Vec3b>(y);
        for (int x = 0; x < W; x++) {
            for (int c = 0; c < 3; c++) {
                input[((size_t)c * H + y) * W + x] =
                    ((float)row[x][c] / 255.f - 0.5f) / 0.5f;
            }
        }
    }

    try {
        Ort::AllocatorWithDefaultOptions allocator;
        auto inputName = eng.cls->GetInputNameAllocated(0, allocator);
        const char* inputNames[] = { inputName.get() };
        auto outputName = eng.cls->GetOutputNameAllocated(0, allocator);
        const char* outputNames[] = { outputName.get() };

        std::vector<int64_t> shape = { 1, 3, H, W };
        Ort::MemoryInfo memInfo = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        Ort::Value tensor = Ort::Value::CreateTensor<float>(
            memInfo, input.data(), input.size(), shape.data(), shape.size());

        auto outputs = eng.cls->Run(Ort::RunOptions{ nullptr },
            inputNames, &tensor, 1, outputNames, 1);

        const float* logits = outputs[0].GetTensorData<float>();
        auto shapeInfo = outputs[0].GetTensorTypeAndShapeInfo();
        size_t n = shapeInfo.GetElementCount();
        if (n < 2) return false;

        // softmax
        float m = std::max(logits[0], logits[1]);
        float e0 = std::exp(logits[0] - m), e1 = std::exp(logits[1] - m);
        float p180 = e1 / (e0 + e1);
        return p180 > 0.7f;   // 类别 1 = 180° 倒置
    } catch (...) {
        return false;
    }
}

// ================================================================
//  rec: CRNN/SVTR 文本识别（CTC 解码）
// ================================================================
static bool RunRecognition(const OcrEngine& eng, const cv::Mat& lineImg,
                           std::string& outText, float& outScore) {
    outText.clear(); outScore = 0.f;
    const int H = eng.recInputH;

    int targetW = (int)std::round((float)lineImg.cols * H / std::max(1, lineImg.rows));
    targetW = std::max(16, std::min(targetW, 1600));

    cv::Mat resized;
    cv::resize(lineImg, resized, cv::Size(targetW, H));

    // 归一化 (x/255 - 0.5)/0.5, BGR
    std::vector<float> input((size_t)3 * H * targetW);
    for (int y = 0; y < H; y++) {
        const cv::Vec3b* row = resized.ptr<cv::Vec3b>(y);
        for (int x = 0; x < targetW; x++) {
            for (int c = 0; c < 3; c++) {
                input[((size_t)c * H + y) * targetW + x] =
                    ((float)row[x][c] / 255.f - 0.5f) / 0.5f;
            }
        }
    }

    try {
        Ort::AllocatorWithDefaultOptions allocator;
        auto inputName = eng.rec->GetInputNameAllocated(0, allocator);
        const char* inputNames[] = { inputName.get() };
        auto outputName = eng.rec->GetOutputNameAllocated(0, allocator);
        const char* outputNames[] = { outputName.get() };

        std::vector<int64_t> shape = { 1, 3, H, targetW };
        Ort::MemoryInfo memInfo = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        Ort::Value tensor = Ort::Value::CreateTensor<float>(
            memInfo, input.data(), input.size(), shape.data(), shape.size());

        auto outputs = eng.rec->Run(Ort::RunOptions{ nullptr },
            inputNames, &tensor, 1, outputNames, 1);

        // 输出 [1, T, N]: T=时间步, N=类别数
        auto shapeInfo = outputs[0].GetTensorTypeAndShapeInfo();
        auto outShape = shapeInfo.GetShape();
        const float* probs = outputs[0].GetTensorData<float>();
        if (outShape.size() < 3) { SetOcrError("rec invalid output shape"); return false; }
        int64_t T = outShape[1], N = outShape[2];

        // CTC 解码: idx=0 为 blank; idx=i → dict[i-1]; 末类为空格(若类别数多于字典+1)
        int lastIndex = -1;
        double scoreSum = 0; int scoreCount = 0;
        std::string text;
        for (int64_t t = 0; t < T; t++) {
            const float* row = probs + (size_t)t * N;
            int best = 0; float bestV = row[0];
            for (int64_t i = 1; i < N; i++) {
                if (row[i] > bestV) { bestV = row[i]; best = (int)i; }
            }
            if (best != 0 && best != lastIndex) {
                int dictIdx = best - 1;
                if (dictIdx < (int)eng.dict.size()) {
                    text += eng.dict[dictIdx];
                } else {
                    text += " ";   // 末尾空格类
                }
            }
            if (best != 0) { scoreSum += bestV; scoreCount++; }
            lastIndex = best;
        }

        outText = std::move(text);
        outScore = scoreCount > 0 ? (float)(scoreSum / scoreCount) : 0.f;
        return true;
    } catch (const Ort::Exception& e) {
        SetOcrError("rec inference failed: " + std::string(e.what()));
        return false;
    }
}

// ================================================================
//  内部: 完整识别流水线（输入任意 Mat，转 BGR）
// ================================================================
struct OcrLine {
    cv::Point2f box[4];
    std::string text;
    float score;
};

static int RecognizeMat(const cv::Mat& input,
                        std::vector<OcrLine>& outLines) {
    // v2.0.0: 原子快照引擎 — 未初始化直接报错; 已初始化则全程持有引用,
    // 即使并发 OcrShutdown, 引擎也由本线程的 shared_ptr 保活到识别结束。
    std::shared_ptr<const OcrEngine> eng = OcrEngineSnapshot();
    if (!eng) {
        return OcrError(OCR_ERR_NOT_INITIALIZED, "call OcrInit first");
    }

    cv::Mat bgr;
    try {
        if (input.channels() == 1) {
            cvtColor(input, bgr, cv::COLOR_GRAY2BGR);
        } else if (input.channels() == 4) {
            cvtColor(input, bgr, cv::COLOR_BGRA2BGR);
        } else if (input.channels() == 3) {
            bgr = input;
        } else {
            return OcrError(OCR_ERR_RECOGNIZE_FAILED, "unsupported channel count");
        }
    } catch (const cv::Exception& e) {
        return OcrError(OCR_ERR_RECOGNIZE_FAILED, std::string("cvtColor: ") + e.what());
    }
    if (bgr.empty() || bgr.cols < 2 || bgr.rows < 2) {
        return OcrError(OCR_ERR_RECOGNIZE_FAILED, "empty image");
    }

    // v2.0.0: 旧版整条流水线持 g_ocrRunMutex 大锁串行化(伪并发)已移除 —
    // onnxruntime Session::Run 线程安全, det/cls/rec 模型与字典均为只读共享,
    // 多线程调用可真正并行推理。

    // 1. det
    std::vector<std::vector<cv::Point2f>> boxes;
    if (!RunDetection(*eng, bgr, boxes, nullptr)) {
        return OCR_ERR_RECOGNIZE_FAILED;
    }

    // 2. 逐框 cls + rec
    for (auto& box : boxes) {
        // 过小的框跳过
        float w = cv::norm(box[0] - box[1]);
        float h = cv::norm(box[0] - box[3]);
        if (w < 3 || h < 3) continue;

        cv::Mat lineImg = CropQuad(bgr, box);
        if (lineImg.empty()) continue;

        // cls: 倒置则旋转 180
        if (NeedRotate180(*eng, lineImg)) {
            cv::rotate(lineImg, lineImg, cv::ROTATE_180);
        }

        // rec
        std::string text; float score = 0;
        if (!RunRecognition(*eng, lineImg, text, score)) continue;
        if (text.empty()) continue;

        OcrLine line;
        for (int i = 0; i < 4; i++) line.box[i] = box[i];
        line.text = std::move(text);
        line.score = score;
        outLines.push_back(std::move(line));
    }
    return OCR_OK;
}

// ================================================================
//  导出函数实现
// ================================================================

static int FillLinesOutput(const std::vector<OcrLine>& lines,
                           OcrLineResult* results, int maxResults, int* outCount) {
    if (outCount) *outCount = (int)lines.size();
    if (!results || maxResults <= 0) return OCR_OK;
    int n = std::min((int)lines.size(), maxResults);
    for (int i = 0; i < n; i++) {
        const OcrLine& src = lines[i];
        OcrLineResult& dst = results[i];
        dst.x1 = (int)src.box[0].x; dst.y1 = (int)src.box[0].y;
        dst.x2 = (int)src.box[1].x; dst.y2 = (int)src.box[1].y;
        dst.x3 = (int)src.box[2].x; dst.y3 = (int)src.box[2].y;
        dst.x4 = (int)src.box[3].x; dst.y4 = (int)src.box[3].y;
        dst.score = src.score;
        dst.reserved = 0;
        size_t len = src.text.size();
        if (len >= sizeof(dst.text)) len = sizeof(dst.text) - 1;
        memcpy(dst.text, src.text.data(), len);
        dst.text[len] = '\0';
    }
    return OCR_OK;
}

static int FillTextOutput(const std::vector<OcrLine>& lines,
                          char* outText, int* inoutTextSize) {
    std::string joined;
    for (size_t i = 0; i < lines.size(); i++) {
        if (i > 0) joined += "\n";
        joined += lines[i].text;
    }
    int need = (int)joined.size() + 1;
    if (!outText || !inoutTextSize || *inoutTextSize < need) {
        if (inoutTextSize) *inoutTextSize = need;
        return OcrError(OCR_ERR_BUFFER_TOO_SMALL,
            "output buffer too small: need " + std::to_string(need));
    }
    memcpy(outText, joined.c_str(), (size_t)need);
    *inoutTextSize = need;
    return OCR_OK;
}

int OcrFindTextFromBytes(const uint8_t* imageBytes, int imageSize,
                         const char* /*languageTag*/,
                         char* outText, int* inoutTextSize) {
    if (!OcrEngineSnapshot()) return OcrError(OCR_ERR_NOT_INITIALIZED, "call OcrInit first");
    if (!imageBytes || imageSize <= 0 || !inoutTextSize)
        return OcrError(OCR_ERR_INVALID_PARAM, "invalid parameters");

    cv::Mat img;
    try {
        cv::Mat buf(1, imageSize, CV_8UC1, (void*)imageBytes);
        img = cv::imdecode(buf, cv::IMREAD_COLOR);
    } catch (const cv::Exception& e) {
        return OcrError(OCR_ERR_DECODE_FAILED, std::string("imdecode: ") + e.what());
    }
    if (img.empty())
        return OcrError(OCR_ERR_DECODE_FAILED, "image decode failed");

    std::vector<OcrLine> lines;
    int ret = RecognizeMat(img, lines);
    if (ret != OCR_OK) return ret;
    return FillTextOutput(lines, outText, inoutTextSize);
}

// v2.1.0: 区域版 — JPEG/PNG 编码字节 + 矩形直接识别,
// Go 侧免去 jpeg→BGRA 解码与像素转换 (解码/裁剪/OCR 全在 DLL 内)
int OcrFindTextFromBytesRegion(const uint8_t* imageBytes, int imageSize,
                               int regionX, int regionY, int regionW, int regionH,
                               char* outText, int* inoutTextSize) {
    if (!OcrEngineSnapshot()) return OcrError(OCR_ERR_NOT_INITIALIZED, "call OcrInit first");
    if (!imageBytes || imageSize <= 0 || !inoutTextSize)
        return OcrError(OCR_ERR_INVALID_PARAM, "invalid parameters");

    cv::Mat img;
    try {
        cv::Mat buf(1, imageSize, CV_8UC1, (void*)imageBytes);
        img = cv::imdecode(buf, cv::IMREAD_COLOR);
    } catch (const cv::Exception& e) {
        return OcrError(OCR_ERR_DECODE_FAILED, std::string("imdecode: ") + e.what());
    }
    if (img.empty())
        return OcrError(OCR_ERR_DECODE_FAILED, "image decode failed");

    // 裁剪区域 (语义同找图系列: 负坐标钳 0, W/H<=0 取到边缘, 越界收缩)
    int x = regionX < 0 ? 0 : regionX;
    int y = regionY < 0 ? 0 : regionY;
    int w = regionW <= 0 ? img.cols - x : regionW;
    int h = regionH <= 0 ? img.rows - y : regionH;
    if (x + w > img.cols) w = img.cols - x;
    if (y + h > img.rows) h = img.rows - y;
    if (w < 2 || h < 2)
        return OcrError(OCR_ERR_INVALID_PARAM, "region out of image bounds");

    cv::Mat roi = img(cv::Rect(x, y, w, h));

    std::vector<OcrLine> lines;
    int ret = RecognizeMat(roi, lines);
    if (ret != OCR_OK) return ret;
    return FillTextOutput(lines, outText, inoutTextSize);
}

int OcrFindTextFromBGRA(const uint8_t* bgraPixels, int width, int height,
                        const char* /*languageTag*/,
                        char* outText, int* inoutTextSize) {
    if (!OcrEngineSnapshot()) return OcrError(OCR_ERR_NOT_INITIALIZED, "call OcrInit first");
    if (!bgraPixels || width <= 0 || height <= 0 || !inoutTextSize)
        return OcrError(OCR_ERR_INVALID_PARAM, "invalid parameters");

    cv::Mat img;
    try {
        img = cv::Mat(height, width, CV_8UC4,
                      const_cast<uint8_t*>(bgraPixels), (size_t)width * 4);
    } catch (const cv::Exception& e) {
        return OcrError(OCR_ERR_INVALID_PARAM, std::string("invalid pixels: ") + e.what());
    }

    std::vector<OcrLine> lines;
    int ret = RecognizeMat(img, lines);
    if (ret != OCR_OK) return ret;
    return FillTextOutput(lines, outText, inoutTextSize);
}

int OcrFindLinesFromBytes(const uint8_t* imageBytes, int imageSize,
                          const char* /*languageTag*/,
                          OcrLineResult* results, int maxResults, int* outCount) {
    if (!OcrEngineSnapshot()) return OcrError(OCR_ERR_NOT_INITIALIZED, "call OcrInit first");
    if (!imageBytes || imageSize <= 0 || !outCount)
        return OcrError(OCR_ERR_INVALID_PARAM, "invalid parameters");

    cv::Mat img;
    try {
        cv::Mat buf(1, imageSize, CV_8UC1, (void*)imageBytes);
        img = cv::imdecode(buf, cv::IMREAD_COLOR);
    } catch (const cv::Exception& e) {
        return OcrError(OCR_ERR_DECODE_FAILED, std::string("imdecode: ") + e.what());
    }
    if (img.empty())
        return OcrError(OCR_ERR_DECODE_FAILED, "image decode failed");

    std::vector<OcrLine> lines;
    int ret = RecognizeMat(img, lines);
    if (ret != OCR_OK) return ret;
    return FillLinesOutput(lines, results, maxResults, outCount);
}

int OcrFindLinesFromBGRA(const uint8_t* bgraPixels, int width, int height,
                         const char* /*languageTag*/,
                         OcrLineResult* results, int maxResults, int* outCount) {
    if (!OcrEngineSnapshot()) return OcrError(OCR_ERR_NOT_INITIALIZED, "call OcrInit first");
    if (!bgraPixels || width <= 0 || height <= 0 || !outCount)
        return OcrError(OCR_ERR_INVALID_PARAM, "invalid parameters");

    cv::Mat img;
    try {
        img = cv::Mat(height, width, CV_8UC4,
                      const_cast<uint8_t*>(bgraPixels), (size_t)width * 4);
    } catch (const cv::Exception& e) {
        return OcrError(OCR_ERR_INVALID_PARAM, std::string("invalid pixels: ") + e.what());
    }

    std::vector<OcrLine> lines;
    int ret = RecognizeMat(img, lines);
    if (ret != OCR_OK) return ret;
    return FillLinesOutput(lines, results, maxResults, outCount);
}

int OcrGetAvailableLanguages(char* outBuffer, int* bufferSize) {
    if (!outBuffer || !bufferSize || *bufferSize <= 0)
        return OcrError(OCR_ERR_INVALID_PARAM, "invalid parameters");
    static const char langs[] = "zh-Hans,zh-Hant,en";
    int need = (int)sizeof(langs);
    if (*bufferSize < need) {
        *bufferSize = need;
        return OcrError(OCR_ERR_BUFFER_TOO_SMALL, "buffer too small");
    }
    memcpy(outBuffer, langs, (size_t)need);
    *bufferSize = need;
    return OCR_OK;
}

OCR_API const char* OcrGetLastError(void) {
    return g_ocrLastError.c_str();
}

// 调试: 返回 det 统计 "maxPred=..., contours=..., boxes=..."
// v2.0.0: 输出缓冲改 thread_local (旧版 static std::string 并发返回互相覆盖/悬空);
//         引擎走原子快照, 与并发识别/Shutdown 安全共存。
OCR_API const char* OcrDebugDet(const uint8_t* bgraPixels, int width, int height) {
    static thread_local std::string out;
    std::shared_ptr<const OcrEngine> eng = OcrEngineSnapshot();
    if (!eng) return "not initialized";
    if (!bgraPixels || width <= 0 || height <= 0) return "invalid params";
    cv::Mat img(height, width, CV_8UC4,
                const_cast<uint8_t*>(bgraPixels), (size_t)width * 4);
    cv::Mat bgr;
    cvtColor(img, bgr, cv::COLOR_BGRA2BGR);
    std::vector<std::vector<cv::Point2f>> boxes;
    OcrDetDebug dbg;
    if (!RunDetection(*eng, bgr, boxes, &dbg)) return "det failed";
    out = "maxPred=" + std::to_string(dbg.maxPred) +
          " contours=" + std::to_string(dbg.contours) +
          " boxes=" + std::to_string(dbg.boxes) +
          " recH=" + std::to_string(eng->recInputH) +
          " clsHxW=" + std::to_string(eng->clsInputH) + "x" + std::to_string(eng->clsInputW) +
          " dict=" + std::to_string(eng->dict.size());
    return out.c_str();
}
