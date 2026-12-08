// 必须先包含 windows.h，并使用 WIN32_LEAN_AND_MEAN 减少冲突
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>

#endif

#include "opencv_findimage.h"
#include <opencv2/opencv.hpp>
#include <string>
#include <vector>
#include <queue>
#include <cstring>

// 线程安全的错误信息存储
// v2.0.0: 改为 thread_local — 全局共享 + mutex 时, 并发调用的错误文本会互相覆盖,
// 且 FindImageGetLastError 返回的 c_str() 在锁释放后可能因其他线程写入而失效。
// thread_local 保证每个调用线程读到自己的最后一次错误, 无锁并发安全。
static thread_local std::string g_lastError = "";

// 设置错误信息
static void SetErrorMsg(const std::string &msg) {
    g_lastError = msg;
}

// DLL版本 (v2.1.0: 新增 OcrFindTextFromBytesRegion 区域识别;
//          v2.0.0: 全模块线程安全改造, 便于 Go 侧确认 DLL 已替换)
static const char *FINDIMAGE_VERSION = "2.1.0";

// 初始化 OpenCV：单线程，避免与 Go runtime 的调度器冲突
static bool g_opencvInited = []() {
    cv::setNumThreads(1);
    return true;
}();

// ===== 内部工具函数 =====

// 从内存字节解码图片
static cv::Mat DecodeFromMemory(const unsigned char *data, int len) {
    if (!data || len <= 0) return cv::Mat();
    cv::Mat buf(1, len, CV_8UC1, (void *) data);
    return cv::imdecode(buf, cv::IMREAD_COLOR);
}

// 映射外部 method 到 OpenCV 枚举
// 外部 API: 0=TM_CCOEFF_NORMED, 1=TM_CCORR_NORMED, 2=TM_SQDIFF_NORMED
// OpenCV : 5=TM_CCOEFF_NORMED, 3=TM_CCORR_NORMED, 1=TM_SQDIFF_NORMED
static int MapToOpenCVMethod(int method, bool &isSqdiff) {
    isSqdiff = (method == 2);
    switch (method) {
        case 1:
            return cv::TM_CCORR_NORMED;
        case 2:
            return cv::TM_SQDIFF_NORMED;
        case 0:
        default:
            return cv::TM_CCOEFF_NORMED;
    }
}

// 内部模板匹配核心（单目标）
static bool TemplateMatchCore(
        const cv::Mat &screen,
        const cv::Mat &tpl,
        double threshold,
        int method,
        cv::Point &matchLoc,
        double &score
) {
    cv::Mat result;
    bool isSqdiff = false;
    int matchMethod = MapToOpenCVMethod(method, isSqdiff);

    try {
        cv::matchTemplate(screen, tpl, result, matchMethod);
    } catch (const cv::Exception &e) {
        SetErrorMsg(std::string("matchTemplate failed: ") + e.what());
        return false;
    }

    if (result.empty()) {
        SetErrorMsg("matchTemplate returned empty result");
        return false;
    }

    double minVal = 0, maxVal = 0;
    cv::Point minLoc, maxLoc;
    cv::minMaxLoc(result, &minVal, &maxVal, &minLoc, &maxLoc);

    if (isSqdiff) {
        matchLoc = minLoc;
        score = 1.0 - minVal;
    } else {
        matchLoc = maxLoc;
        score = maxVal;
    }

    return score >= threshold;
}

// 内部多目标匹配核心
static int TemplateMatchMultiCore(
        const cv::Mat &screen,
        const cv::Mat &tpl,
        double threshold,
        int method,
        MatchResult *results,
        int maxResults
) {
    cv::Mat result;
    bool isSqdiff = false;
    int matchMethod = MapToOpenCVMethod(method, isSqdiff);

    try {
        cv::matchTemplate(screen, tpl, result, matchMethod);
    } catch (const cv::Exception &e) {
        SetErrorMsg(std::string("matchTemplate failed: ") + e.what());
        return -1;
    }

    std::vector<cv::Point> locations;
    std::vector<double> scores;

    for (int y = 0; y < result.rows; y++) {
        for (int x = 0; x < result.cols; x++) {
            double val = isSqdiff ? (1.0 - result.at<float>(y, x))
                                  : result.at<float>(y, x);

            if (val >= threshold) {
                bool tooClose = false;
                cv::Point candidate(x + tpl.cols / 2, y + tpl.rows / 2);

                for (size_t i = 0; i < locations.size(); i++) {
                    int dx = candidate.x - locations[i].x;
                    int dy = candidate.y - locations[i].y;
                    if (dx * dx + dy * dy < (tpl.cols * tpl.cols + tpl.rows * tpl.rows) / 4) {
                        tooClose = true;
                        break;
                    }
                }

                if (!tooClose) {
                    locations.push_back(candidate);
                    scores.push_back(val);
                }
            }
        }
    }

    int count = (int) locations.size();
    if (count > maxResults) count = maxResults;

    for (int i = 0; i < count; i++) {
        results[i].x = locations[i].x;
        results[i].y = locations[i].y;
        results[i].score = scores[i];
    }
    return count;
}

// 内部：计算区域内指定颜色的占比
static bool CalcRegionColorRatio(
        const cv::Mat &img,
        int regionX, int regionY, int regionW, int regionH,
        int colorB, int colorG, int colorR,
        int tolerance,
        double &ratio
) {
    int x = regionX, y = regionY;
    int w = regionW <= 0 ? img.cols : regionW;
    int h = regionH <= 0 ? img.rows : regionH;

    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x + w > img.cols) w = img.cols - x;
    if (y + h > img.rows) h = img.rows - y;
    if (w <= 0 || h <= 0) {
        SetErrorMsg("region out of image bounds");
        return false;
    }

    cv::Rect roi(x, y, w, h);
    cv::Mat region = img(roi);

    long long totalPixels = (long long) w * h;
    long long matchedPixels = 0;
    int tB = colorB, tG = colorG, tR = colorR;
    int tol = tolerance < 0 ? 0 : tolerance;

    for (int row = 0; row < region.rows; row++) {
        const cv::Vec3b *ptr = region.ptr<cv::Vec3b>(row);
        for (int col = 0; col < region.cols; col++) {
            int b = ptr[col][0], g = ptr[col][1], r = ptr[col][2];
            if (std::abs(b - tB) <= tol &&
                std::abs(g - tG) <= tol &&
                std::abs(r - tR) <= tol) {
                matchedPixels++;
            }
        }
    }

    ratio = (double) matchedPixels / (double) totalPixels;
    return true;
}

// 内部：计算区域平均颜色
static bool CalcRegionMeanColor(
        const cv::Mat &img,
        int regionX, int regionY, int regionW, int regionH,
        int &outB, int &outG, int &outR
) {
    int x = regionX, y = regionY;
    int w = regionW <= 0 ? img.cols : regionW;
    int h = regionH <= 0 ? img.rows : regionH;

    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x + w > img.cols) w = img.cols - x;
    if (y + h > img.rows) h = img.rows - y;
    if (w <= 0 || h <= 0) {
        SetErrorMsg("region out of image bounds");
        return false;
    }

    cv::Rect roi(x, y, w, h);
    cv::Scalar mean = cv::mean(img(roi));
    outB = (int) mean[0];
    outG = (int) mean[1];
    outR = (int) mean[2];
    return true;
}

// ===== 路径版本 API =====

FINDIMAGE_API int FindImageOne(
        const char *screenPath,
        const char *templatePath,
        double *threshold,
        int method,
        int *resultX,
        int *resultY,
        double *matchScore
) {
    SetErrorMsg("");

    if (!screenPath || !templatePath) {
        SetErrorMsg("screenPath or templatePath is null");
        return -1;
    }
    if (!resultX || !resultY || !matchScore || !threshold) {
        SetErrorMsg("output pointers or threshold is null");
        return -1;
    }

    double thr = *threshold;

    cv::Mat screen = cv::imread(screenPath, cv::IMREAD_COLOR);
    if (screen.empty()) {
        SetErrorMsg(std::string("Failed to read screen image: ") + screenPath);
        return -1;
    }

    cv::Mat tpl = cv::imread(templatePath, cv::IMREAD_COLOR);
    if (tpl.empty()) {
        SetErrorMsg(std::string("Failed to read template image: ") + templatePath);
        return -2;
    }

    if (tpl.cols > screen.cols || tpl.rows > screen.rows) {
        SetErrorMsg("Template image is larger than screen image");
        return -3;
    }

    cv::Point matchLoc;
    double score = 0.0;
    bool found = TemplateMatchCore(screen, tpl, thr, method, matchLoc, score);

    if (found) {
        *resultX = matchLoc.x + tpl.cols / 2;
        *resultY = matchLoc.y + tpl.rows / 2;
        *matchScore = score;
        return 1;
    } else {
        *resultX = -1;
        *resultY = -1;
        *matchScore = score;
        return 0;
    }
}

FINDIMAGE_API int FindImageMulti(
        const char *screenPath,
        const char *templatePath,
        double *threshold,
        int method,
        MatchResult *results,
        int maxResults,
        int *actualCount
) {
    SetErrorMsg("");

    if (!screenPath || !templatePath) {
        SetErrorMsg("screenPath or templatePath is null");
        return -1;
    }
    if (!results || !actualCount || !threshold) {
        SetErrorMsg("output pointers or threshold is null");
        return -1;
    }

    double thr = *threshold;

    cv::Mat screen = cv::imread(screenPath, cv::IMREAD_COLOR);
    if (screen.empty()) {
        SetErrorMsg(std::string("Failed to read screen image: ") + screenPath);
        return -1;
    }

    cv::Mat tpl = cv::imread(templatePath, cv::IMREAD_COLOR);
    if (tpl.empty()) {
        SetErrorMsg(std::string("Failed to read template image: ") + templatePath);
        return -2;
    }

    if (tpl.cols > screen.cols || tpl.rows > screen.rows) {
        SetErrorMsg("Template image is larger than screen image");
        return -3;
    }

    int count = TemplateMatchMultiCore(screen, tpl, thr, method, results, maxResults);
    *actualCount = count >= 0 ? count : 0;
    return count;
}





// ===== BGRA 像素直查 API (v1.8.0) =====
// 屏幕图直接用 BGRA 像素, 跳过 PNG 解码, 用于实时流回调中每帧找图。
// 内部把 BGRA→BGR 后调 TemplateMatchCore, 与 FindImageOneFromMemory 行为一致。

// 从 BGRA 像素构造 BGR cv::Mat (拷贝一次, 把 4 通道压成 3 通道)
static cv::Mat MatFromBGRA(const unsigned char* bgraData, int width, int height) {
    if (!bgraData || width <= 0 || height <= 0) return cv::Mat();
    // 零拷贝包装 4 通道
    cv::Mat bgra(height, width, CV_8UC4, (void*)bgraData);
    cv::Mat bgr;
    cv::cvtColor(bgra, bgr, cv::COLOR_BGRA2BGR);
    return bgr;
}

FINDIMAGE_API int FindImageOneFromBGRA(
        const unsigned char* bgraData, int width, int height,
        const unsigned char* templateData, int templateLen,
        double* threshold,
        int method,
        int* resultX,
        int* resultY,
        double* matchScore
) {
    SetErrorMsg("");

    if (!bgraData || !templateData) {
        SetErrorMsg("bgraData or templateData is null");
        return -1;
    }
    if (!resultX || !resultY || !matchScore || !threshold) {
        SetErrorMsg("output pointers or threshold is null");
        return -1;
    }

    double thr = *threshold;

    cv::Mat screen = MatFromBGRA(bgraData, width, height);
    if (screen.empty()) {
        SetErrorMsg("Failed to build screen Mat from BGRA (invalid width/height?)");
        return -1;
    }

    cv::Mat tpl = DecodeFromMemory(templateData, templateLen);
    if (tpl.empty()) {
        SetErrorMsg("Failed to decode template image from memory");
        return -2;
    }

    if (tpl.cols > screen.cols || tpl.rows > screen.rows) {
        SetErrorMsg("Template image is larger than screen image");
        return -3;
    }

    cv::Point matchLoc;
    double score = 0.0;
    bool found = TemplateMatchCore(screen, tpl, thr, method, matchLoc, score);

    if (found) {
        *resultX = matchLoc.x + tpl.cols / 2;
        *resultY = matchLoc.y + tpl.rows / 2;
        *matchScore = score;
        return 1;
    } else {
        *resultX = -1;
        *resultY = -1;
        *matchScore = score;
        return 0;
    }
}

FINDIMAGE_API int FindImageMultiFromBGRA(
        const unsigned char* bgraData, int width, int height,
        const unsigned char* templateData, int templateLen,
        double* threshold,
        int method,
        MatchResult* results,
        int maxResults,
        int* actualCount
) {
    SetErrorMsg("");

    if (!bgraData || !templateData) {
        SetErrorMsg("bgraData or templateData is null");
        return -1;
    }
    if (!results || !actualCount || !threshold) {
        SetErrorMsg("output pointers or threshold is null");
        return -1;
    }

    double thr = *threshold;

    cv::Mat screen = MatFromBGRA(bgraData, width, height);
    if (screen.empty()) {
        SetErrorMsg("Failed to build screen Mat from BGRA (invalid width/height?)");
        return -1;
    }

    cv::Mat tpl = DecodeFromMemory(templateData, templateLen);
    if (tpl.empty()) {
        SetErrorMsg("Failed to decode template image from memory");
        return -2;
    }

    if (tpl.cols > screen.cols || tpl.rows > screen.rows) {
        SetErrorMsg("Template image is larger than screen image");
        return -3;
    }

    int count = TemplateMatchMultiCore(screen, tpl, thr, method, results, maxResults);
    *actualCount = count >= 0 ? count : 0;
    return count;
}








// ===== 内存字节版本 API =====

FINDIMAGE_API int FindImageOneFromMemory(
        const unsigned char *screenData, int screenLen,
        const unsigned char *templateData, int templateLen,
        double *threshold,
        int method,
        int *resultX,
        int *resultY,
        double *matchScore
) {
    SetErrorMsg("");

    if (!screenData || !templateData) {
        SetErrorMsg("screenData or templateData is null");
        return -1;
    }
    if (!resultX || !resultY || !matchScore || !threshold) {
        SetErrorMsg("output pointers or threshold is null");
        return -1;
    }

    double thr = *threshold;

    cv::Mat screen = DecodeFromMemory(screenData, screenLen);
    if (screen.empty()) {
        SetErrorMsg("Failed to decode screen image from memory");
        return -1;
    }

    cv::Mat tpl = DecodeFromMemory(templateData, templateLen);
    if (tpl.empty()) {
        SetErrorMsg("Failed to decode template image from memory");
        return -2;
    }

    if (tpl.cols > screen.cols || tpl.rows > screen.rows) {
        SetErrorMsg("Template image is larger than screen image");
        return -3;
    }

    cv::Point matchLoc;
    double score = 0.0;
    bool found = TemplateMatchCore(screen, tpl, thr, method, matchLoc, score);

    if (found) {
        *resultX = matchLoc.x + tpl.cols / 2;
        *resultY = matchLoc.y + tpl.rows / 2;
        *matchScore = score;
        return 1;
    } else {
        *resultX = -1;
        *resultY = -1;
        *matchScore = score;
        return 0;
    }
}

FINDIMAGE_API int FindImageMultiFromMemory(
        const unsigned char *screenData, int screenLen,
        const unsigned char *templateData, int templateLen,
        double *threshold,
        int method,
        MatchResult *results,
        int maxResults,
        int *actualCount
) {
    SetErrorMsg("");

    if (!screenData || !templateData) {
        SetErrorMsg("screenData or templateData is null");
        return -1;
    }
    if (!results || !actualCount || !threshold) {
        SetErrorMsg("output pointers or threshold is null");
        return -1;
    }

    double thr = *threshold;

    cv::Mat screen = DecodeFromMemory(screenData, screenLen);
    if (screen.empty()) {
        SetErrorMsg("Failed to decode screen image from memory");
        return -1;
    }

    cv::Mat tpl = DecodeFromMemory(templateData, templateLen);
    if (tpl.empty()) {
        SetErrorMsg("Failed to decode template image from memory");
        return -2;
    }

    if (tpl.cols > screen.cols || tpl.rows > screen.rows) {
        SetErrorMsg("Template image is larger than screen image");
        return -3;
    }

    int count = TemplateMatchMultiCore(screen, tpl, thr, method, results, maxResults);
    *actualCount = count >= 0 ? count : 0;
    return count;
}

// ===== 区域颜色检测 API =====

FINDIMAGE_API int GetRegionColorRatio(
        const unsigned char *imageData, int imageLen,
        int regionX, int regionY, int regionW, int regionH,
        int colorB, int colorG, int colorR,
        int tolerance,
        double *ratio
) {
    SetErrorMsg("");

    if (!imageData || !ratio) {
        SetErrorMsg("imageData or ratio is null");
        return -1;
    }

    cv::Mat img = DecodeFromMemory(imageData, imageLen);
    if (img.empty()) {
        SetErrorMsg("Failed to decode image from memory");
        return -1;
    }

    double r = 0.0;
    if (!CalcRegionColorRatio(img, regionX, regionY, regionW, regionH,
                              colorB, colorG, colorR, tolerance, r)) {
        return -2;
    }

    *ratio = r;
    return 1;
}

FINDIMAGE_API int GetRegionColorRatioFromFile(
        const char *imagePath,
        int regionX, int regionY, int regionW, int regionH,
        int colorB, int colorG, int colorR,
        int tolerance,
        double *ratio
) {
    SetErrorMsg("");

    if (!imagePath || !ratio) {
        SetErrorMsg("imagePath or ratio is null");
        return -1;
    }

    cv::Mat img = cv::imread(imagePath, cv::IMREAD_COLOR);
    if (img.empty()) {
        SetErrorMsg(std::string("Failed to read image: ") + imagePath);
        return -1;
    }

    double r = 0.0;
    if (!CalcRegionColorRatio(img, regionX, regionY, regionW, regionH,
                              colorB, colorG, colorR, tolerance, r)) {
        return -2;
    }

    *ratio = r;
    return 1;
}

FINDIMAGE_API int GetRegionMeanColor(
        const unsigned char *imageData, int imageLen,
        int regionX, int regionY, int regionW, int regionH,
        int *outB, int *outG, int *outR
) {
    SetErrorMsg("");

    if (!imageData || !outB || !outG || !outR) {
        SetErrorMsg("imageData or output pointers is null");
        return -1;
    }

    cv::Mat img = DecodeFromMemory(imageData, imageLen);
    if (img.empty()) {
        SetErrorMsg("Failed to decode image from memory");
        return -1;
    }

    int b = 0, g = 0, r = 0;
    if (!CalcRegionMeanColor(img, regionX, regionY, regionW, regionH, b, g, r)) {
        return -2;
    }

    *outB = b;
    *outG = g;
    *outR = r;
    return 1;
}

// ===== 寻路相关 API =====

// 内部：裁剪区域，返回有效 ROI
static cv::Rect ClampRegion(const cv::Mat &img, int regionX, int regionY, int regionW, int regionH) {
    int x = regionX < 0 ? 0 : regionX;
    int y = regionY < 0 ? 0 : regionY;
    int w = regionW <= 0 ? img.cols - x : regionW;
    int h = regionH <= 0 ? img.rows - y : regionH;
    if (x + w > img.cols) w = img.cols - x;
    if (y + h > img.rows) h = img.rows - y;
    if (w < 0) w = 0;
    if (h < 0) h = 0;
    return cv::Rect(x, y, w, h);
}

// 内部：生成颜色匹配掩码
static cv::Mat BuildColorMask(const cv::Mat &img, int colorB, int colorG, int colorR, int tolerance) {
    cv::Mat mask = cv::Mat::zeros(img.rows, img.cols, CV_8UC1);
    int tol = tolerance < 0 ? 0 : tolerance;
    for (int row = 0; row < img.rows; row++) {
        const cv::Vec3b *src = img.ptr<cv::Vec3b>(row);
        uchar *dst = mask.ptr<uchar>(row);
        for (int col = 0; col < img.cols; col++) {
            int b = src[col][0], g = src[col][1], r = src[col][2];
            if (std::abs(b - colorB) <= tol &&
                std::abs(g - colorG) <= tol &&
                std::abs(r - colorR) <= tol) {
                dst[col] = 255;
            }
        }
    }
    return mask;
}

FINDIMAGE_API int FindColorBlob(
        const unsigned char *imageData, int imageLen,
        int regionX, int regionY, int regionW, int regionH,
        int colorB, int colorG, int colorR,
        int tolerance, int minArea,
        ColorBlob *blobs, int maxBlobs, int *actualCount
) {
    SetErrorMsg("");

    if (!imageData || !blobs || !actualCount) {
        SetErrorMsg("imageData, blobs or actualCount is null");
        return -1;
    }
    *actualCount = 0;

    cv::Mat img = DecodeFromMemory(imageData, imageLen);
    if (img.empty()) {
        SetErrorMsg("Failed to decode image from memory");
        return -1;
    }

    cv::Rect roi = ClampRegion(img, regionX, regionY, regionW, regionH);
    if (roi.width <= 0 || roi.height <= 0) {
        SetErrorMsg("region out of image bounds");
        return -2;
    }

    cv::Mat subImg = img(roi);
    cv::Mat mask = BuildColorMask(subImg, colorB, colorG, colorR, tolerance);

    cv::Mat labels, stats, centroids;
    int numLabels = cv::connectedComponentsWithStats(mask, labels, stats, centroids, 8, CV_32S);
    // numLabels 包含背景(0)，实际连通区域数量 = numLabels - 1

    int count = 0;
    int minA = minArea < 0 ? 0 : minArea;
    for (int i = 1; i < numLabels && count < maxBlobs; i++) {
        int area = stats.at<int>(i, cv::CC_STAT_AREA);
        if (area < minA) continue;

        blobs[count].area = area;
        blobs[count].boundX = roi.x + stats.at<int>(i, cv::CC_STAT_LEFT);
        blobs[count].boundY = roi.y + stats.at<int>(i, cv::CC_STAT_TOP);
        blobs[count].boundW = stats.at<int>(i, cv::CC_STAT_WIDTH);
        blobs[count].boundH = stats.at<int>(i, cv::CC_STAT_HEIGHT);
        blobs[count].centerX = roi.x + (int) centroids.at<double>(i, 0);
        blobs[count].centerY = roi.y + (int) centroids.at<double>(i, 1);
        count++;
    }

    *actualCount = count;
    return 1;
}

FINDIMAGE_API int FloodFillRegion(
        const unsigned char *imageData, int imageLen,
        int startX, int startY,
        int colorB, int colorG, int colorR,
        int tolerance,
        int *outArea,
        int *outBoundX, int *outBoundY, int *outBoundW, int *outBoundH
) {
    SetErrorMsg("");

    if (!imageData || !outArea || !outBoundX || !outBoundY || !outBoundW || !outBoundH) {
        SetErrorMsg("imageData or output pointers is null");
        return -1;
    }
    *outArea = 0;
    *outBoundX = *outBoundY = *outBoundW = *outBoundH = 0;

    cv::Mat img = DecodeFromMemory(imageData, imageLen);
    if (img.empty()) {
        SetErrorMsg("Failed to decode image from memory");
        return -1;
    }

    if (startX < 0 || startY < 0 || startX >= img.cols || startY >= img.rows) {
        SetErrorMsg("start point out of image bounds");
        return -2;
    }

    // 检查起点颜色是否匹配
    cv::Vec3b startColor = img.at<cv::Vec3b>(startY, startX);
    int tol = tolerance < 0 ? 0 : tolerance;
    if (std::abs((int) startColor[0] - colorB) > tol ||
        std::abs((int) startColor[1] - colorG) > tol ||
        std::abs((int) startColor[2] - colorR) > tol) {
        SetErrorMsg("start point color does not match target color");
        return -3;
    }

    // BFS 泛洪填充，避免 OpenCV floodFill 对 mask 的复杂处理
    cv::Mat visited = cv::Mat::zeros(img.rows, img.cols, CV_8UC1);
    std::vector<cv::Point> stack;
    stack.push_back(cv::Point(startX, startY));
    visited.at<uchar>(startY, startX) = 1;

    long long area = 0;
    int minX = startX, minY = startY, maxX = startX, maxY = startY;

    // 8 邻接
    const int dx[8] = {1, -1, 0, 0, 1, -1, 1, -1};
    const int dy[8] = {0, 0, 1, -1, 1, 1, -1, -1};

    while (!stack.empty()) {
        cv::Point p = stack.back();
        stack.pop_back();
        area++;

        if (p.x < minX) minX = p.x;
        if (p.y < minY) minY = p.y;
        if (p.x > maxX) maxX = p.x;
        if (p.y > maxY) maxY = p.y;

        for (int k = 0; k < 8; k++) {
            int nx = p.x + dx[k];
            int ny = p.y + dy[k];
            if (nx < 0 || ny < 0 || nx >= img.cols || ny >= img.rows) continue;
            if (visited.at<uchar>(ny, nx)) continue;

            cv::Vec3b c = img.at<cv::Vec3b>(ny, nx);
            if (std::abs((int) c[0] - colorB) <= tol &&
                std::abs((int) c[1] - colorG) <= tol &&
                std::abs((int) c[2] - colorR) <= tol) {
                visited.at<uchar>(ny, nx) = 1;
                stack.push_back(cv::Point(nx, ny));
            }
        }
    }

    *outArea = (int) area;
    *outBoundX = minX;
    *outBoundY = minY;
    *outBoundW = maxX - minX + 1;
    *outBoundH = maxY - minY + 1;
    return 1;
}

FINDIMAGE_API int BuildGridMap(
        const unsigned char *imageData, int imageLen,
        int regionX, int regionY, int regionW, int regionH,
        int walkableB, int walkableG, int walkableR,
        int tolerance, int tileSize,
        double *walkableThreshold,
        unsigned char *gridMap, int gridMapSize,
        int *gridW, int *gridH
) {
    SetErrorMsg("");

    if (!imageData || !gridMap || !gridW || !gridH || !walkableThreshold) {
        SetErrorMsg("imageData, gridMap, gridW, gridH or walkableThreshold is null");
        return -1;
    }
    *gridW = 0;
    *gridH = 0;

    cv::Mat img = DecodeFromMemory(imageData, imageLen);
    if (img.empty()) {
        SetErrorMsg("Failed to decode image from memory");
        return -1;
    }

    cv::Rect roi = ClampRegion(img, regionX, regionY, regionW, regionH);
    if (roi.width <= 0 || roi.height <= 0) {
        SetErrorMsg("region out of image bounds");
        return -2;
    }

    if (tileSize <= 0) tileSize = 16;
    int ts = tileSize;

    int cols = (roi.width + ts - 1) / ts;
    int rows = (roi.height + ts - 1) / ts;
    int need = cols * rows;
    if (need > gridMapSize) {
        SetErrorMsg("gridMap buffer too small");
        return -3;
    }

    int tol = tolerance < 0 ? 0 : tolerance;
    double thrIn = *walkableThreshold;
    double thr = thrIn < 0.0 ? 0.0 : (thrIn > 1.0 ? 1.0 : thrIn);

    cv::Mat subImg = img(roi);
    int idx = 0;
    for (int gy = 0; gy < rows; gy++) {
        for (int gx = 0; gx < cols; gx++) {
            int x0 = gx * ts;
            int y0 = gy * ts;
            int x1 = std::min(x0 + ts, roi.width);
            int y1 = std::min(y0 + ts, roi.height);
            int cellW = x1 - x0;
            int cellH = y1 - y0;
            long long total = (long long) cellW * cellH;
            long long matched = 0;

            for (int yy = y0; yy < y1; yy++) {
                const cv::Vec3b *ptr = subImg.ptr<cv::Vec3b>(yy);
                for (int xx = x0; xx < x1; xx++) {
                    int b = ptr[xx][0], g = ptr[xx][1], r = ptr[xx][2];
                    if (std::abs(b - walkableB) <= tol &&
                        std::abs(g - walkableG) <= tol &&
                        std::abs(r - walkableR) <= tol) {
                        matched++;
                    }
                }
            }

            double ratio = (double) matched / (double) total;
            gridMap[idx++] = (ratio >= thr) ? 1 : 0;
        }
    }

    *gridW = cols;
    *gridH = rows;
    return 1;
}

FINDIMAGE_API int EdgeDetect(
        const unsigned char *imageData, int imageLen,
        int regionX, int regionY, int regionW, int regionH,
        double *lowThreshold, double *highThreshold,
        int minArea,
        ContourInfo *contours, int maxContours, int *actualCount
) {
    SetErrorMsg("");

    if (!imageData || !contours || !actualCount || !lowThreshold || !highThreshold) {
        SetErrorMsg("imageData, contours, actualCount, lowThreshold or highThreshold is null");
        return -1;
    }
    *actualCount = 0;

    cv::Mat img = DecodeFromMemory(imageData, imageLen);
    if (img.empty()) {
        SetErrorMsg("Failed to decode image from memory");
        return -1;
    }

    cv::Rect roi = ClampRegion(img, regionX, regionY, regionW, regionH);
    if (roi.width <= 0 || roi.height <= 0) {
        SetErrorMsg("region out of image bounds");
        return -2;
    }

    cv::Mat subImg = img(roi);
    cv::Mat gray, edges;
    cv::cvtColor(subImg, gray, cv::COLOR_BGR2GRAY);
    cv::Canny(gray, edges, *lowThreshold, *highThreshold, 3);

    // 闭运算连接断开的边缘
    cv::Mat kernel = cv::getStructuringElement(cv::MORPH_RECT, cv::Size(3, 3));
    cv::morphologyEx(edges, edges, cv::MORPH_CLOSE, kernel);

    std::vector<std::vector<cv::Point>> contourPoints;
    std::vector<cv::Vec4i> hierarchy;
    cv::findContours(edges, contourPoints, hierarchy, cv::RETR_EXTERNAL, cv::CHAIN_APPROX_SIMPLE);

    int count = 0;
    int minA = minArea < 0 ? 0 : minArea;
    for (size_t i = 0; i < contourPoints.size() && count < maxContours; i++) {
        double a = cv::contourArea(contourPoints[i]);
        if ((int) a < minA) continue;

        cv::Rect b = cv::boundingRect(contourPoints[i]);
        cv::Moments m = cv::moments(contourPoints[i]);
        int cx = (int) (m.m10 / (m.m00 + 1e-9));
        int cy = (int) (m.m01 / (m.m00 + 1e-9));

        contours[count].area = (int) a;
        contours[count].boundX = roi.x + b.x;
        contours[count].boundY = roi.y + b.y;
        contours[count].boundW = b.width;
        contours[count].boundH = b.height;
        contours[count].centerX = roi.x + cx;
        contours[count].centerY = roi.y + cy;
        count++;
    }

    *actualCount = count;
    return 1;
}

// ===== 朝向检测 API =====
// 内部工具：从颜色掩码提取旋转矩形数组
static int ExtractRotatedRectsFromMask(
        const cv::Mat &mask,
        int offsetX, int offsetY,
        int minArea,
        RotatedRectInfo *rects, int maxRects
) {
    std::vector<std::vector<cv::Point>> contourPoints;
    std::vector<cv::Vec4i> hierarchy;
    cv::findContours(mask.clone(), contourPoints, hierarchy, cv::RETR_EXTERNAL, cv::CHAIN_APPROX_SIMPLE);

    int count = 0;
    int minA = minArea < 0 ? 0 : minArea;
    for (size_t i = 0; i < contourPoints.size() && count < maxRects; i++) {
        double a = cv::contourArea(contourPoints[i]);
        if ((int) a < minA) continue;

        cv::RotatedRect rr = cv::minAreaRect(contourPoints[i]);
        // OpenCV 4.x: RotatedRect.size 的 width/height
        // minAreaRect 返回 angle 范围 [-90, 0)
        rects[count].centerX = rr.center.x + offsetX;
        rects[count].centerY = rr.center.y + offsetY;
        rects[count].width = (float) rr.size.width;
        rects[count].height = (float) rr.size.height;
        rects[count].angle = (float) rr.angle;
        count++;
    }
    return count;
}

FINDIMAGE_API int FindColorDirection(
        const unsigned char *imageData, int imageLen,
        int regionX, int regionY, int regionW, int regionH,
        int colorB, int colorG, int colorR,
        int tolerance, int minArea,
        RotatedRectInfo *rects, int maxRects, int *actualCount
) {
    SetErrorMsg("");

    if (!imageData || !rects || !actualCount) {
        SetErrorMsg("imageData, rects or actualCount is null");
        return -1;
    }
    *actualCount = 0;

    cv::Mat img = DecodeFromMemory(imageData, imageLen);
    if (img.empty()) {
        SetErrorMsg("Failed to decode image from memory");
        return -1;
    }

    cv::Rect roi = ClampRegion(img, regionX, regionY, regionW, regionH);
    if (roi.width <= 0 || roi.height <= 0) {
        SetErrorMsg("region out of image bounds");
        return -2;
    }

    cv::Mat subImg = img(roi);
    // 用单点颜色 + 容差构造 inRange 的上下界
    int tol = tolerance < 0 ? 0 : tolerance;
    cv::Scalar low(colorB - tol < 0 ? 0 : colorB - tol,
                   colorG - tol < 0 ? 0 : colorG - tol,
                   colorR - tol < 0 ? 0 : colorR - tol);
    cv::Scalar high(colorB + tol > 255 ? 255 : colorB + tol,
                    colorG + tol > 255 ? 255 : colorG + tol,
                    colorR + tol > 255 ? 255 : colorR + tol);
    cv::Mat mask;
    cv::inRange(subImg, low, high, mask);

    int count = ExtractRotatedRectsFromMask(mask, roi.x, roi.y, minArea, rects, maxRects);
    *actualCount = count;
    return 1;
}

FINDIMAGE_API int FindColorDirectionRange(
        const unsigned char *imageData, int imageLen,
        int regionX, int regionY, int regionW, int regionH,
        int colorLowB, int colorLowG, int colorLowR,
        int colorHighB, int colorHighG, int colorHighR,
        int minArea,
        RotatedRectInfo *rects, int maxRects, int *actualCount
) {
    SetErrorMsg("");

    if (!imageData || !rects || !actualCount) {
        SetErrorMsg("imageData, rects or actualCount is null");
        return -1;
    }
    *actualCount = 0;

    cv::Mat img = DecodeFromMemory(imageData, imageLen);
    if (img.empty()) {
        SetErrorMsg("Failed to decode image from memory");
        return -1;
    }

    cv::Rect roi = ClampRegion(img, regionX, regionY, regionW, regionH);
    if (roi.width <= 0 || roi.height <= 0) {
        SetErrorMsg("region out of image bounds");
        return -2;
    }

    cv::Mat subImg = img(roi);
    cv::Scalar low(colorLowB < 0 ? 0 : (colorLowB > 255 ? 255 : colorLowB),
                   colorLowG < 0 ? 0 : (colorLowG > 255 ? 255 : colorLowG),
                   colorLowR < 0 ? 0 : (colorLowR > 255 ? 255 : colorLowR));
    cv::Scalar high(colorHighB < 0 ? 0 : (colorHighB > 255 ? 255 : colorHighB),
                    colorHighG < 0 ? 0 : (colorHighG > 255 ? 255 : colorHighG),
                    colorHighR < 0 ? 0 : (colorHighR > 255 ? 255 : colorHighR));
    cv::Mat mask;
    cv::inRange(subImg, low, high, mask);

    int count = ExtractRotatedRectsFromMask(mask, roi.x, roi.y, minArea, rects, maxRects);
    *actualCount = count;
    return 1;
}

FINDIMAGE_API int GetDirectionAngle(
        const unsigned char *imageData, int imageLen,
        int regionX, int regionY, int regionW, int regionH,
        int colorB, int colorG, int colorR,
        int tolerance, int minArea,
        float *outAngle,
        float *outCenterX, float *outCenterY,
        float *outW, float *outH
) {
    SetErrorMsg("");

    if (!imageData || !outAngle || !outCenterX || !outCenterY || !outW || !outH) {
        SetErrorMsg("imageData or output pointers is null");
        return -1;
    }
    *outAngle = 0.0f;
    *outCenterX = *outCenterY = 0.0f;
    *outW = *outH = 0.0f;

    cv::Mat img = DecodeFromMemory(imageData, imageLen);
    if (img.empty()) {
        SetErrorMsg("Failed to decode image from memory");
        return -1;
    }

    cv::Rect roi = ClampRegion(img, regionX, regionY, regionW, regionH);
    if (roi.width <= 0 || roi.height <= 0) {
        SetErrorMsg("region out of image bounds");
        return -2;
    }

    cv::Mat subImg = img(roi);
    int tol = tolerance < 0 ? 0 : tolerance;
    cv::Scalar low(colorB - tol < 0 ? 0 : colorB - tol,
                   colorG - tol < 0 ? 0 : colorG - tol,
                   colorR - tol < 0 ? 0 : colorR - tol);
    cv::Scalar high(colorB + tol > 255 ? 255 : colorB + tol,
                    colorG + tol > 255 ? 255 : colorG + tol,
                    colorR + tol > 255 ? 255 : colorR + tol);
    cv::Mat mask;
    cv::inRange(subImg, low, high, mask);

    std::vector<std::vector<cv::Point>> contourPoints;
    std::vector<cv::Vec4i> hierarchy;
    cv::findContours(mask.clone(), contourPoints, hierarchy, cv::RETR_EXTERNAL, cv::CHAIN_APPROX_SIMPLE);

    int minA = minArea < 0 ? 0 : minArea;
    double maxArea = 0;
    bool found = false;
    cv::RotatedRect bestRect;

    for (size_t i = 0; i < contourPoints.size(); i++) {
        double a = cv::contourArea(contourPoints[i]);
        if ((int) a < minA) continue;
        if (a > maxArea) {
            maxArea = a;
            bestRect = cv::minAreaRect(contourPoints[i]);
            found = true;
        }
    }

    if (!found) {
        return 0;  // 未找到
    }

    *outAngle = (float) bestRect.angle;
    *outCenterX = (float) bestRect.center.x + (float) roi.x;
    *outCenterY = (float) bestRect.center.y + (float) roi.y;
    *outW = (float) bestRect.size.width;
    *outH = (float) bestRect.size.height;
    return 1;
}

// ===== 通用 API =====

FINDIMAGE_API const char *FindImageGetLastError() {
    return g_lastError.c_str();
}

FINDIMAGE_API const char *FindImageGetVersion() {
    return FINDIMAGE_VERSION;
}

// ===== 运动检测 =====

FINDIMAGE_API int DetectMotion(
        const unsigned char *prevFrame, int prevLen,
        const unsigned char *currFrame, int currLen,
        double threshold,
        int minArea,
        int *outXs, int *outYs, int *outWs, int *outHs,
        int maxRects,
        int *actualCount
) {
    SetErrorMsg("");

    if (!prevFrame || !currFrame || !actualCount) {
        SetErrorMsg("prevFrame, currFrame or actualCount is null");
        return -1;
    }
    if (!outXs || !outYs || !outWs || !outHs) {
        SetErrorMsg("output array pointers are null");
        return -1;
    }
    *actualCount = 0;

    cv::Mat prev = DecodeFromMemory(prevFrame, prevLen);
    if (prev.empty()) {
        SetErrorMsg("Failed to decode prevFrame");
        return -2;
    }
    cv::Mat curr = DecodeFromMemory(currFrame, currLen);
    if (curr.empty()) {
        SetErrorMsg("Failed to decode currFrame");
        return -3;
    }

    // 尺寸不同则缩放到同一尺寸
    if (prev.cols != curr.cols || prev.rows != curr.rows) {
        cv::resize(curr, curr, cv::Size(prev.cols, prev.rows));
    }

    cv::Mat prevGray, currGray, diff;
    cv::cvtColor(prev, prevGray, cv::COLOR_BGR2GRAY);
    cv::cvtColor(curr, currGray, cv::COLOR_BGR2GRAY);

    cv::absdiff(prevGray, currGray, diff);
    cv::threshold(diff, diff, threshold, 255, cv::THRESH_BINARY);

    // 形态学操作：膨胀连接相邻运动区域，腐蚀去噪
    cv::Mat kernel = cv::getStructuringElement(cv::MORPH_RECT, cv::Size(3, 3));
    cv::dilate(diff, diff, kernel);
    cv::erode(diff, diff, kernel);

    std::vector<std::vector<cv::Point>> contours;
    cv::findContours(diff, contours, cv::RETR_EXTERNAL, cv::CHAIN_APPROX_SIMPLE);

    int count = 0;
    int minA = minArea < 0 ? 0 : minArea;
    for (size_t i = 0; i < contours.size() && count < maxRects; i++) {
        double area = cv::contourArea(contours[i]);
        if ((int) area < minA) continue;

        cv::Rect r = cv::boundingRect(contours[i]);
        outXs[count] = r.x;
        outYs[count] = r.y;
        outWs[count] = r.width;
        outHs[count] = r.height;
        count++;
    }

    *actualCount = count;
    return count;
}

// ===== 地图拼接 =====

FINDIMAGE_API int StitchMap(
        const unsigned char **images,
        int *imageLens,
        int imageCount,
        unsigned char **outPixels,
        int *outLen,
        int *outWidth, int *outHeight
) {
    SetErrorMsg("");

    if (!images || !imageLens || !outPixels || !outLen || !outWidth || !outHeight) {
        SetErrorMsg("parameter pointers are null");
        return -1;
    }
    *outPixels = nullptr;
    *outLen = 0;
    *outWidth = 0;
    *outHeight = 0;

    if (imageCount < 2) {
        SetErrorMsg("need at least 2 images to stitch");
        return -2;
    }

    std::vector<cv::Mat> mats;
    mats.reserve(imageCount);
    for (int i = 0; i < imageCount; i++) {
        if (!images[i] || imageLens[i] <= 0) {
            SetErrorMsg(std::string("image ") + std::to_string(i) + " is null or empty");
            return -1;
        }
        cv::Mat m = DecodeFromMemory(images[i], imageLens[i]);
        if (m.empty()) {
            SetErrorMsg(std::string("Failed to decode image ") + std::to_string(i));
            return -1;
        }
        mats.push_back(m);
    }

    cv::Ptr<cv::Stitcher> stitcher = cv::Stitcher::create(cv::Stitcher::PANORAMA);
    cv::Mat result;
    cv::Stitcher::Status status = stitcher->stitch(mats, result);

    if (status != cv::Stitcher::OK) {
        if (status == cv::Stitcher::ERR_NEED_MORE_IMGS) {
            SetErrorMsg("stitching failed: need more images or insufficient overlap");
        } else if (status == cv::Stitcher::ERR_HOMOGRAPHY_EST_FAIL) {
            SetErrorMsg("stitching failed: homography estimation failed");
        } else if (status == cv::Stitcher::ERR_CAMERA_PARAMS_ADJUST_FAIL) {
            SetErrorMsg("stitching failed: camera params adjust failed");
        } else {
            SetErrorMsg("stitching failed: unknown error");
        }
        return -2;
    }

    // 编码为 PNG
    std::vector<uchar> buf;
    if (!cv::imencode(".png", result, buf)) {
        SetErrorMsg("Failed to encode stitched result to PNG");
        return -3;
    }

    int size = (int) buf.size();
    unsigned char *pixels = new unsigned char[size];
    std::memcpy(pixels, buf.data(), size);

    *outPixels = pixels;
    *outLen = size;
    *outWidth = result.cols;
    *outHeight = result.rows;
    return 0;
}

FINDIMAGE_API void FreeStitchResult(unsigned char *pixels) {
    if (pixels) {
        delete[] pixels;
    }
}

// ===== A* 寻路 =====

// 内部：曼哈顿距离启发函数
static inline int HeuristicManhattan(int x1, int y1, int x2, int y2) {
    return std::abs(x1 - x2) + std::abs(y1 - y2);
}

// 内部：切比雪夫距离启发函数（八方向用）
static inline int HeuristicChebyshev(int x1, int y1, int x2, int y2) {
    int dx = std::abs(x1 - x2);
    int dy = std::abs(y1 - y2);
    return (dx > dy) ? dx : dy;
}

// A* 节点
struct AStarNode {
    int x, y;
    int f; // g + h
    // 优先队列默认大顶堆，用 greater 实现小顶堆
    bool operator>(const AStarNode &o) const { return f > o.f; }
};

FINDIMAGE_API int FindPath(
        const unsigned char *grid,
        int gridW, int gridH,
        int startX, int startY,
        int endX, int endY,
        int *outPathX, int *outPathY,
        int maxPathLen,
        int allowDiagonal
) {
    SetErrorMsg("");

    if (!grid || !outPathX || !outPathY) {
        SetErrorMsg("grid, outPathX or outPathY is null");
        return -1;
    }
    if (gridW <= 0 || gridH <= 0) {
        SetErrorMsg("grid dimensions must be positive");
        return -2;
    }
    if (startX < 0 || startY < 0 || startX >= gridW || startY >= gridH) {
        SetErrorMsg("start point out of grid bounds");
        return -3;
    }
    if (endX < 0 || endY < 0 || endX >= gridW || endY >= gridH) {
        SetErrorMsg("end point out of grid bounds");
        return -4;
    }
    if (maxPathLen < 2) {
        SetErrorMsg("maxPathLen must be at least 2");
        return -5;
    }

    int startIdx = startY * gridW + startX;
    int endIdx = endY * gridW + endX;

    if (grid[startIdx] == 0) {
        SetErrorMsg("start point is on an obstacle");
        return -6;
    }
    if (grid[endIdx] == 0) {
        SetErrorMsg("end point is on an obstacle");
        return -7;
    }

    // 起终点相同
    if (startX == endX && startY == endY) {
        outPathX[0] = startX;
        outPathY[0] = startY;
        return 1;
    }

    int totalCells = gridW * gridH;
    std::vector<int> gScore(totalCells, INT_MAX);
    std::vector<int> parent(totalCells, -1);
    std::vector<bool> closed(totalCells, false);

    std::priority_queue<AStarNode, std::vector<AStarNode>, std::greater<AStarNode>> open;

    gScore[startIdx] = 0;
    int h0 = allowDiagonal ? HeuristicChebyshev(startX, startY, endX, endY)
                           : HeuristicManhattan(startX, startY, endX, endY);
    open.push({startX, startY, h0});

    // 方向定义
    const int dx4[4] = {1, -1, 0, 0};
    const int dy4[4] = {0, 0, 1, -1};
    const int cost4[4] = {10, 10, 10, 10}; // 四方向步进代价 (整数避免浮点)

    const int dx8[8] = {1, -1, 0, 0, 1, -1, 1, -1};
    const int dy8[8] = {0, 0, 1, -1, 1, 1, -1, -1};
    const int cost8[8] = {10, 10, 10, 10, 14, 14, 14, 14}; // 对角线 ~14 ≈ 10*sqrt(2)

    const int *dx = allowDiagonal ? dx8 : dx4;
    const int *dy = allowDiagonal ? dy8 : dy4;
    const int *costs = allowDiagonal ? cost8 : cost4;
    int dirCount = allowDiagonal ? 8 : 4;

    bool found = false;

    while (!open.empty()) {
        AStarNode cur = open.top();
        open.pop();

        int curIdx = cur.y * gridW + cur.x;
        if (cur.x == endX && cur.y == endY) {
            found = true;
            break;
        }
        if (closed[curIdx]) continue;
        closed[curIdx] = true;

        for (int d = 0; d < dirCount; d++) {
            int nx = cur.x + dx[d];
            int ny = cur.y + dy[d];
            if (nx < 0 || ny < 0 || nx >= gridW || ny >= gridH) continue;

            int nIdx = ny * gridW + nx;
            if (closed[nIdx] || grid[nIdx] == 0) continue;

            // 对角线移动时，检查是否斜穿障碍角
            if (allowDiagonal && dx[d] != 0 && dy[d] != 0) {
                int idx1 = cur.y * gridW + nx;        // 水平邻格
                int idx2 = ny * gridW + cur.x;        // 垂直邻格
                if (grid[idx1] == 0 && grid[idx2] == 0) continue;
            }

            int newG = gScore[curIdx] + costs[d];
            if (newG < gScore[nIdx]) {
                gScore[nIdx] = newG;
                parent[nIdx] = curIdx;
                int h = allowDiagonal ? HeuristicChebyshev(nx, ny, endX, endY)
                                      : HeuristicManhattan(nx, ny, endX, endY);
                open.push({nx, ny, newG + h});
            }
        }
    }

    if (!found) {
        SetErrorMsg("no path found");
        return 0;
    }

    // 回溯路径
    std::vector<int> pathIndices;
    int idx = endIdx;
    while (idx != -1) {
        pathIndices.push_back(idx);
        idx = parent[idx];
    }

    int pathLen = (int) pathIndices.size();
    if (pathLen > maxPathLen) {
        SetErrorMsg("path length exceeds maxPathLen");
        return 0;
    }

    // 反转为从起点到终点
    for (int i = 0; i < pathLen; i++) {
        int pIdx = pathIndices[pathLen - 1 - i];
        outPathX[i] = pIdx % gridW;
        outPathY[i] = pIdx / gridW;
    }

    return pathLen;
}

// ===== 多尺度模板匹配 =====

FINDIMAGE_API int FindImageMultiScale(
        const unsigned char *screenBytes, int screenLen,
        const unsigned char *templateBytes, int templateLen,
        double threshold,
        int method,
        double scaleMin, double scaleMax, double scaleStep,
        int *outX, int *outY,
        double *outScore,
        double *outScale
) {
    SetErrorMsg("");

    if (!screenBytes || !templateBytes || !outX || !outY || !outScore || !outScale) {
        SetErrorMsg("parameter pointers are null");
        return -2;
    }
    *outX = -1;
    *outY = -1;
    *outScore = 0.0;
    *outScale = 1.0;

    cv::Mat screen = DecodeFromMemory(screenBytes, screenLen);
    if (screen.empty()) {
        SetErrorMsg("Failed to decode screen image");
        return -3;
    }
    cv::Mat tpl = DecodeFromMemory(templateBytes, templateLen);
    if (tpl.empty()) {
        SetErrorMsg("Failed to decode template image");
        return -4;
    }

    if (scaleMin <= 0 || scaleMax < scaleMin || scaleStep <= 0) {
        SetErrorMsg("invalid scale parameters");
        return -5;
    }

    double bestScore = -1.0;
    int bestX = -1, bestY = -1;
    double bestScale = 1.0;
    bool isSqdiff = false;
    int cvMethod = MapToOpenCVMethod(method, isSqdiff);

    for (double s = scaleMin; s <= scaleMax + 1e-9; s += scaleStep) {
        int newW = (int) (tpl.cols * s);
        int newH = (int) (tpl.rows * s);
        if (newW < 5 || newH < 5) continue;
        if (newW > screen.cols || newH > screen.rows) continue;

        cv::Mat scaledTpl;
        cv::resize(tpl, scaledTpl, cv::Size(newW, newH));

        cv::Mat result;
        try {
            cv::matchTemplate(screen, scaledTpl, result, cvMethod);
        } catch (const cv::Exception &) {
            continue;
        }

        double minVal = 0, maxVal = 0;
        cv::Point minLoc, maxLoc;
        cv::minMaxLoc(result, &minVal, &maxVal, &minLoc, &maxLoc);

        double score;
        cv::Point loc;
        if (isSqdiff) {
            score = 1.0 - minVal;
            loc = minLoc;
        } else {
            score = maxVal;
            loc = maxLoc;
        }

        if (score > bestScore) {
            bestScore = score;
            bestX = loc.x + newW / 2;
            bestY = loc.y + newH / 2;
            bestScale = s;
        }
    }

    if (bestScore < 0 || bestScore < threshold) {
        *outScore = bestScore;
        return -1;
    }

    *outX = bestX;
    *outY = bestY;
    *outScore = bestScore;
    *outScale = bestScale;
    return 0;
}

// ===== 直方图比较 =====

FINDIMAGE_API int CompareHistogram(
        const unsigned char *imageA, int lenA,
        const unsigned char *imageB, int lenB,
        int method,
        double *outSimilarity
) {
    SetErrorMsg("");

    if (!imageA || !imageB || !outSimilarity) {
        SetErrorMsg("imageA, imageB or outSimilarity is null");
        return -1;
    }
    *outSimilarity = 0.0;

    if (method < 0 || method > 3) {
        SetErrorMsg("invalid comparison method, must be 0-3");
        return -2;
    }

    cv::Mat a = DecodeFromMemory(imageA, lenA);
    if (a.empty()) {
        SetErrorMsg("Failed to decode imageA");
        return -3;
    }
    cv::Mat b = DecodeFromMemory(imageB, lenB);
    if (b.empty()) {
        SetErrorMsg("Failed to decode imageB");
        return -4;
    }

    // 统一尺寸
    if (a.cols != b.cols || a.rows != b.rows) {
        cv::resize(b, b, cv::Size(a.cols, a.rows));
    }

    // HSV 颜色空间：H(50 bins) + S(60 bins) = 二维直方图
    cv::Mat hsvA, hsvB;
    cv::cvtColor(a, hsvA, cv::COLOR_BGR2HSV);
    cv::cvtColor(b, hsvB, cv::COLOR_BGR2HSV);

    int hBins = 50, sBins = 60;
    int histSize[] = {hBins, sBins};
    float hRange[] = {0, 180};
    float sRange[] = {0, 256};
    const float *ranges[] = {hRange, sRange};
    int channels[] = {0, 1};

    cv::Mat histA, histB;
    cv::calcHist(&hsvA, 1, channels, cv::Mat(), histA, 2, histSize, ranges, true);
    cv::normalize(histA, histA, 0, 1, cv::NORM_MINMAX);
    cv::calcHist(&hsvB, 1, channels, cv::Mat(), histB, 2, histSize, ranges, true);
    cv::normalize(histB, histB, 0, 1, cv::NORM_MINMAX);

    double similarity = cv::compareHist(histA, histB, method);
    *outSimilarity = similarity;
    return 0;
}

// DLL入口
BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
    }
    return TRUE;
}
