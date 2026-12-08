// ================================================================
//  capture_ops.cpp — 视频采集设备捕获实现 (v1.9.0 句柄模式)
//  （采集卡 / OBS虚拟摄像头 / 普通摄像头 / RTSP-网络流 / 本地视频文件）
//
//  会话模型:
//    CapSession 是 DLL 内部结构体, 包含 cv::VideoCapture + 推流线程 + 状态。
//    一个进程可同时持有 N 个 CapSession (不同设备/URL), 互不干扰。
//    句柄生命周期: CapOpen/CapOpenURL 创建 → 各种操作 → CapClose 释放。
//
//  实现:
//    枚举: Media Foundation (MFEnumDeviceSources) — 能看到采集卡、
//          OBS 28+ 虚拟摄像头(MF设备) 及普通摄像头
//    本地设备打开: OpenCV VideoCapture(CAP_MSMF)，失败时回退 CAP_DSHOW
//          （兼容个别只提供 DirectShow 驱动的老采集卡）
//    URL 流打开:    网络流走 CAP_FFMPEG (依赖 opencv_videoio_ffmpeg4100_64.dll)
//                   本地文件走 CAP_MSMF 优先, CAP_FFMPEG 回退
//                   通过 OPENCV_FFMPEG_CAPTURE_OPTIONS 设置 rtsp_transport/stimeout/buffer_size
//    实时推流:      CapStreamStart 启动该 session 的后台线程, 持续 read() 并回调
//                  各 session 独立线程, 互不干扰
//  索引约定: CapEnumDevices 与 CAP_MSMF 都用同一套 MF 枚举顺序，
//            因此枚举结果的下标可直接传给 CapOpen。
// ================================================================

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#define CAPTURE_OPS_EXPORTS
#include "capture_ops.h"
#include "dbg_view_internal.h"   // CapPreview 复用 DbgView 全局 GUI 线程

#include <mfapi.h>
#include <mfidl.h>

#include <opencv2/opencv.hpp>
#include <mutex>
#include <thread>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <string>
#include <memory>
#include <vector>

#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mfplat.lib")

// ================================================================
//  会话结构体 (DLL 内部, 调用方只拿指针)
// ================================================================
struct CapSession;

// 内部: 停止预览 (抓帧线程 + DbgView 窗口), 定义见 ⑩
static void StopPreview(CapSession* s);

struct CapSession {
    std::mutex             capMutex;        // 保护 cap 的本会话内线程安全
    cv::VideoCapture*      cap = nullptr;   // OpenCV 视频源

    // v2.0.0: ctlMutex 串行化本会话的 推流/预览 线程生命周期操作
    // (Start/Stop/Close 并发时对 std::thread 对象的赋值/join 竞态 = UB)
    std::mutex             ctlMutex;

    // 推流线程状态 (本会话独立)
    std::mutex             streamMutex;     // 保护 callback/userData
    std::atomic<bool>      streamRunning{false};
    std::atomic<bool>      streamStopFlag{false};
    std::atomic<int>       streamTargetFps{0};
    std::thread            streamThread;    // 仅在持有 ctlMutex 时读写/join
    CapFrameCallback       streamCallback = nullptr;
    void*                  streamUserData = nullptr;

    // 预览窗口 (v1.9.2: 基于 DbgView 全局 GUI 线程, 多窗口不互卡)
    // v2.0.0: previewView 改 atomic — 推流/预览抓帧线程每帧读,
    // Start/Stop 在别的线程写, 普通指针读写并发 = 数据竞争
    std::atomic<DbgView*>  previewView{ nullptr };
    std::atomic<bool>      previewGrabRunning{false};
    std::thread            previewGrabThread;   // 仅在持有 ctlMutex 时读写/join
    bool                   isNetStream = false; // 网络实时流 (RTSP 等): read() 自带节奏, 预览不额外限速


    ~CapSession() {
        // 先停预览, 再停推流, 最后释放 cap (v2.0.0: 持 ctlMutex,
        // 与并发的 CapStreamStop/CapPreviewStop 互斥, 防止 double-join)
        std::lock_guard<std::mutex> ctlLock(ctlMutex);
        StopPreview(this);
        if (streamRunning.load()) {
            streamStopFlag.store(true);
            if (streamThread.joinable()) streamThread.join();
        }
        if (cap) { delete cap; cap = nullptr; }
    }
};

// v2.0.0: CapOpenURL 全程串行化 — 函数内 _putenv 修改进程级环境变量
// OPENCV_FFMPEG_CAPTURE_OPTIONS (rtsp_transport/stimeout 等), 并发打开多个
// URL 流时会互相覆盖选项且 getenv/putenv 竞态 → 必须把 putenv+打开 放在同一临界区
static std::mutex g_capOpenMutex;

// ================================================================
//  全局错误信息 (线程局部, 多线程互不污染)
// ================================================================
static thread_local std::string g_lastError;

static void SetError(const std::string& msg) { g_lastError = msg; }

// 宽字符 → UTF-8
static std::string WToUtf8(const wchar_t* ws) {
    if (!ws || !*ws) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string out((size_t)n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, &out[0], n, nullptr, nullptr);
    return out;
}

// UTF-8 → 本地 ANSI (OpenCV Win32 窗口标题用 ANSI, 直接传 UTF-8 中文会乱码)
// 链路: UTF-8 → UTF-16 → ANSI(系统代码页)
static std::string Utf8ToNative(const char* utf8) {
    if (!utf8 || !utf8[0]) return std::string();
    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, nullptr, 0);
    if (wlen <= 0) return utf8;
    std::wstring wide((size_t)wlen - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, &wide[0], wlen);
    int alen = WideCharToMultiByte(CP_ACP, 0, wide.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (alen <= 0) return utf8;
    std::string out((size_t)alen - 1, '\0');
    WideCharToMultiByte(CP_ACP, 0, wide.c_str(), -1, &out[0], alen, nullptr, nullptr);
    return out;
}

// 判断是否为网络流 URL（rtsp/rtmp/http/https/udp/tcp）
static bool IsNetworkUrl(const char* url) {
    if (!url) return false;
    return _strnicmp(url, "rtsp://",   7) == 0
           || _strnicmp(url, "rtmp://",   7) == 0
           || _strnicmp(url, "http://",   7) == 0
           || _strnicmp(url, "https://",  8) == 0
           || _strnicmp(url, "udp://",    6) == 0
           || _strnicmp(url, "tcp://",    6) == 0;
}

// 检查本地文件是否存在
static bool FileExists(const char* path) {
    if (!path) return false;
    DWORD attr = GetFileAttributesA(path);
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

// Windows 路径转 file:// URL, 绕过 ffmpeg 把 "C:" 当协议名的 bug
// "C:\3.mp4" / "C:/3.mp4"  -> "file:///C:/3.mp4"
static std::string PathToFileURL(const char* path) {
    if (!path) return "";
    std::string p = path;
    // 反斜杠 → 正斜杠
    for (auto& c : p) if (c == '\\') c = '/';
    // 形如 X:/...  转成 file:///X:/...
    if (p.size() >= 2 && p[1] == ':') {
        return "file:///" + p;
    }
    return p;
}

// 内部: 抓一帧并转 BGRA (调用方已持有 capMutex)
static bool GrabBgraLocked(CapSession* s, cv::Mat& bgra) {
    if (!s || !s->cap) {
        SetError("会话未打开或无效");
        return false;
    }
    cv::Mat frame;
    if (!s->cap->read(frame) || frame.empty()) {
        SetError("读取帧失败（信号丢失或设备断开）");
        return false;
    }
    if (frame.channels() == 3) {
        cv::cvtColor(frame, bgra, cv::COLOR_BGR2BGRA);
    } else if (frame.channels() == 4) {
        bgra = frame.clone();
    } else if (frame.channels() == 1) {
        cv::cvtColor(frame, bgra, cv::COLOR_GRAY2BGRA);
    } else {
        SetError("不支持的通道数: " + std::to_string(frame.channels()));
        return false;
    }
    return true;
}

// ================================================================
//  ① 枚举视频输入设备
// ================================================================
extern "C" CAP_API int CapEnumDevices(char* outNames, int bufSize, int* outCount) {
    if (!outCount) return CAP_ERR_INVALID_PARAM;
    *outCount = 0;
    if (outNames && bufSize > 0) outNames[0] = '\0';

    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    if (FAILED(hr)) {
        SetError("MFStartup failed");
        return CAP_ERR_ENUM_FAILED;
    }

    IMFAttributes* pAttrs = nullptr;
    hr = MFCreateAttributes(&pAttrs, 1);
    if (FAILED(hr)) {
        SetError("MFCreateAttributes failed");
        return CAP_ERR_ENUM_FAILED;
    }
    hr = pAttrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                         MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);

    IMFActivate** ppDevices = nullptr;
    UINT32 count = 0;
    if (SUCCEEDED(hr)) hr = MFEnumDeviceSources(pAttrs, &ppDevices, &count);
    pAttrs->Release();
    if (FAILED(hr)) {
        SetError("MFEnumDeviceSources failed");
        return CAP_ERR_ENUM_FAILED;
    }

    std::string joined;
    for (UINT32 i = 0; i < count; i++) {
        WCHAR* name = nullptr;
        UINT32 len = 0;
        if (SUCCEEDED(ppDevices[i]->GetAllocatedString(
                MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name, &len))) {
            if (!joined.empty()) joined += '\n';
            joined += WToUtf8(name);
            CoTaskMemFree(name);
        }
        ppDevices[i]->Release();
    }
    CoTaskMemFree(ppDevices);

    *outCount = (int)count;
    if (!outNames || bufSize <= 0) return CAP_OK;

    if ((int)joined.size() + 1 > bufSize) {
        SetError("名字缓冲区不足");
        return CAP_ERR_BUFFER_TOO_SMALL;
    }
    memcpy(outNames, joined.c_str(), joined.size() + 1);
    return CAP_OK;
}

// ================================================================
//  ② 打开设备 (按索引)
// ================================================================
extern "C" CAP_API CapSession* CapOpen(int deviceIndex, int width, int height, int fps) {
    if (deviceIndex < 0) {
        SetError("deviceIndex 非法");
        return nullptr;
    }

    std::unique_ptr<CapSession> s(new CapSession());

    cv::VideoCapture* cap = nullptr;
    // MSMF 优先（枚举顺序与 MFEnumDeviceSources 一致）
    try {
        cap = new cv::VideoCapture(deviceIndex, cv::CAP_MSMF);
        if (!cap->isOpened()) { delete cap; cap = nullptr; }
    } catch (...) {
        delete cap; cap = nullptr;
    }
    // DSHOW 回退
    if (!cap) {
        try {
            cap = new cv::VideoCapture(deviceIndex, cv::CAP_DSHOW);
            if (!cap->isOpened()) { delete cap; cap = nullptr; }
        } catch (...) {
            delete cap; cap = nullptr;
        }
    }
    if (!cap) {
        SetError("无法打开设备 " + std::to_string(deviceIndex) +
                 "（索引越界或设备被占用，如 OBS 正在使用）");
        return nullptr;
    }

    if (width > 0 && height > 0) {
        cap->set(cv::CAP_PROP_FRAME_WIDTH, (double)width);
        cap->set(cv::CAP_PROP_FRAME_HEIGHT, (double)height);
    }
    if (fps > 0) cap->set(cv::CAP_PROP_FPS, (double)fps);

    s->cap = cap;
    return s.release();
}

// ================================================================
//  ②' 打开 URL 流 (RTSP / RTMP / HTTP / 本地文件)
//  v1.9.1: 加详细诊断 + 多 URL 形式尝试 (Windows 路径转 file:/// 兜底)
// ================================================================
extern "C" CAP_API CapSession* CapOpenURL(const char* url, int width, int height, int fps, int transport) {
    // v2.0.0: 全程串行 — putenv(OPENCV_FFMPEG_CAPTURE_OPTIONS) + VideoCapture 构造
    // 必须在同一临界区, 否则并发打开两个流 (如一个 TCP 一个 UDP) 选项互相污染
    std::lock_guard<std::mutex> openLock(g_capOpenMutex);

    if (!url || !url[0]) {
        SetError("url 为空");
        return nullptr;
    }

    std::unique_ptr<CapSession> s(new CapSession());

    const bool isNet = IsNetworkUrl(url);

    // 本地文件: 先检查存在性, 给明确错误
    if (!isNet && !FileExists(url)) {
        SetError(std::string("文件不存在: ") + url);
        return nullptr;
    }

    // FFMPEG 捕获选项（仅网络流）
    if (isNet) {
        std::string opts;
        if (transport == 1)      opts = "rtsp_transport=tcp";
        else if (transport == 2) opts = "rtsp_transport=udp";
        if (!opts.empty()) opts += ";";
        opts += "stimeout=5000000";
        opts += ";buffer_size=1048576";
        std::string envSet = "OPENCV_FFMPEG_CAPTURE_OPTIONS=" + opts;
        _putenv(envSet.c_str());
    } else {
        // 清空网络流选项, 避免污染本地文件打开
        _putenv("OPENCV_FFMPEG_CAPTURE_OPTIONS=");
    }

    // 准备多种 URL 形式尝试 (Windows 路径 ffmpeg 解析 bug 的兜底)
    std::vector<std::string> urlVariants;
    urlVariants.push_back(url);
    if (!isNet) {
        std::string fileUrl = PathToFileURL(url);
        if (fileUrl != url) {
            urlVariants.push_back(fileUrl);
        }
    }

    cv::VideoCapture* cap = nullptr;
    std::string diagErrors;  // 收集每次尝试的失败原因, 给诊断

    // 尝试用 (URL, 后端) 组合打开, 失败时记录详细错误
    auto tryOpen = [&](const std::string& urlStr, int apiPreference, const char* apiName) -> bool {
        try {
            cap = new cv::VideoCapture(urlStr, apiPreference);
            if (!cap->isOpened()) {
                delete cap; cap = nullptr;
                diagErrors += std::string(apiName) + "[" + urlStr + "]: isOpened()=false; ";
                return false;
            }
            return true;
        } catch (const cv::Exception& e) {
            delete cap; cap = nullptr;
            diagErrors += std::string(apiName) + "[" + urlStr + "]: " + e.what() + "; ";
            return false;
        } catch (const std::exception& e) {
            delete cap; cap = nullptr;
            diagErrors += std::string(apiName) + "[" + urlStr + "]: std: " + e.what() + "; ";
            return false;
        } catch (...) {
            delete cap; cap = nullptr;
            diagErrors += std::string(apiName) + "[" + urlStr + "]: unknown exception; ";
            return false;
        }
    };

    bool ok = false;
    if (isNet) {
        // 网络流只试 FFMPEG
        ok = tryOpen(url, cv::CAP_FFMPEG, "FFMPEG");
    } else {
        // 本地文件: 多 URL 形式 × 多后端, 全部尝试
        for (const auto& urlVar : urlVariants) {
            if (tryOpen(urlVar, cv::CAP_MSMF,   "MSMF"))   { ok = true; break; }
            if (tryOpen(urlVar, cv::CAP_FFMPEG, "FFMPEG")) { ok = true; break; }
            if (tryOpen(urlVar, cv::CAP_ANY,    "ANY"))    { ok = true; break; }
        }
    }

    if (!ok) {
        SetError("无法打开流: " + std::string(url) + " | 尝试详情: " + diagErrors);
        return nullptr;
    }

    if (width > 0 && height > 0) {
        cap->set(cv::CAP_PROP_FRAME_WIDTH, (double)width);
        cap->set(cv::CAP_PROP_FRAME_HEIGHT, (double)height);
    }
    if (fps > 0) cap->set(cv::CAP_PROP_FPS, (double)fps);
    cap->set(cv::CAP_PROP_BUFFERSIZE, 1.0);

    s->cap = cap;
    s->isNetStream = isNet;
    return s.release();
}

// ================================================================
//  ③ 关闭会话
// ================================================================
extern "C" CAP_API void CapClose(CapSession* session) {
    if (!session) return;
    // 析构里会停推流线程 + 释放 cap
    delete session;
}

// ================================================================
//  ④ 查询画面尺寸
// ================================================================
extern "C" CAP_API int CapGetFrameSize(CapSession* session, int* outWidth, int* outHeight) {
    if (!session) return CAP_ERR_INVALID_PARAM;
    if (!outWidth || !outHeight) return CAP_ERR_INVALID_PARAM;
    *outWidth = 0;
    *outHeight = 0;

    std::lock_guard<std::mutex> lock(session->capMutex);
    if (!session->cap) {
        SetError("会话未打开");
        return CAP_ERR_NOT_OPEN;
    }
    int w = (int)session->cap->get(cv::CAP_PROP_FRAME_WIDTH);
    int h = (int)session->cap->get(cv::CAP_PROP_FRAME_HEIGHT);
    if (w <= 0 || h <= 0) {
        cv::Mat frame;
        if (!session->cap->read(frame) || frame.empty()) {
            SetError("读取帧失败（信号未锁定?）");
            return CAP_ERR_GRAB_FAILED;
        }
        w = frame.cols;
        h = frame.rows;
    }
    *outWidth = w;
    *outHeight = h;
    return CAP_OK;
}

// ================================================================
//  ⑤ 抓帧 (BGRA)
// ================================================================
extern "C" CAP_API int CapGrabFrame(
        CapSession* session,
        uint8_t*    outBuffer,
        int         bufferSize,
        int*        outWidth,
        int*        outHeight
) {
    if (!session) return CAP_ERR_INVALID_PARAM;
    if (!outWidth || !outHeight) return CAP_ERR_INVALID_PARAM;
    *outWidth = 0;
    *outHeight = 0;

    std::lock_guard<std::mutex> lock(session->capMutex);

    cv::Mat bgra;
    if (!GrabBgraLocked(session, bgra)) return CAP_ERR_GRAB_FAILED;

    int w = bgra.cols, h = bgra.rows;
    *outWidth = w;
    *outHeight = h;
    size_t need = (size_t)w * h * 4;
    if (!outBuffer || (size_t)bufferSize < need) {
        SetError("缓冲区不足: 需要 " + std::to_string(need) + " 字节");
        return CAP_ERR_BUFFER_TOO_SMALL;
    }
    memcpy(outBuffer, bgra.data, need);
    return CAP_OK;
}

// ================================================================
//  ⑥ 抓帧并编码 PNG
// ================================================================
extern "C" CAP_API int CapGrabFrameToPNG(
        CapSession* session,
        uint8_t*    outPngBuffer,
        int*        inoutPngSize
) {
    if (!session) return CAP_ERR_INVALID_PARAM;
    if (!inoutPngSize) return CAP_ERR_INVALID_PARAM;
    int bufSize = *inoutPngSize;
    *inoutPngSize = 0;

    std::lock_guard<std::mutex> lock(session->capMutex);

    cv::Mat bgra;
    if (!GrabBgraLocked(session, bgra)) return CAP_ERR_GRAB_FAILED;

    std::vector<uchar> png;
    std::vector<int> params = { cv::IMWRITE_PNG_COMPRESSION, 3 };
    if (!cv::imencode(".png", bgra, png, params)) {
        SetError("PNG 编码失败");
        return CAP_ERR_ENCODE_FAILED;
    }

    size_t need = png.size();
    *inoutPngSize = (int)need;
    if (!outPngBuffer || (size_t)bufSize < need) {
        SetError("PNG 缓冲区不足: 需要 " + std::to_string(need) + " 字节");
        return CAP_ERR_BUFFER_TOO_SMALL;
    }
    memcpy(outPngBuffer, png.data(), need);
    return CAP_OK;
}

// ================================================================
//  ⑦ 错误查询
// ================================================================
extern "C" CAP_API const char* CapGetLastError(void) {
    return g_lastError.c_str();
}

// ================================================================
//  ⑧ 后台推流线程 (每 session 独立)
// ================================================================
static void StreamLoop(CapSession* s) {
    const int targetFps = s->streamTargetFps.load(std::memory_order_acquire);
    const auto frameInterval = std::chrono::microseconds(
            targetFps > 0 ? (1000000LL / targetFps) : 0);
    auto lastTime = std::chrono::steady_clock::now();

    while (!s->streamStopFlag.load(std::memory_order_acquire)) {
        // ---- 抓帧（短持锁）----
        cv::Mat frame;
        bool ok = false;
        {
            std::lock_guard<std::mutex> lock(s->capMutex);
            if (!s->cap) break;
            ok = s->cap->read(frame);
        }
        if (!ok || frame.empty()) {
            SetError("Stream: 抓帧失败（信号丢失或流断开）");
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }

        // ---- 预览开启时, 送最新帧给预览窗口 (DbgView, 不额外抢帧) ----
        if (DbgView* pv = s->previewView.load(std::memory_order_acquire)) {
            DbgViewSetFrameMat(pv, frame);
        }

        // ---- 转 BGRA（不持 cap 锁）----
        cv::Mat bgra;
        if (frame.channels() == 3) {
            cv::cvtColor(frame, bgra, cv::COLOR_BGR2BGRA);
        } else if (frame.channels() == 4) {
            bgra = frame.clone();
        } else if (frame.channels() == 1) {
            cv::cvtColor(frame, bgra, cv::COLOR_GRAY2BGRA);
        } else {
            SetError("Stream: 不支持的通道数 " + std::to_string(frame.channels()));
            continue;
        }

        // ---- 调回调（不持任何锁）----
        CapFrameCallback cb;
        void* userData;
        {
            std::lock_guard<std::mutex> lock(s->streamMutex);
            cb = s->streamCallback;
            userData = s->streamUserData;
        }
        if (cb) {
            int keepGoing = cb(bgra.data, bgra.cols, bgra.rows, userData);
            if (keepGoing != 0) break;
        }

        // ---- FPS 限速 ----
        if (targetFps > 0) {
            auto elapsed = std::chrono::steady_clock::now() - lastTime;
            if (elapsed < frameInterval) {
                std::this_thread::sleep_for(frameInterval - elapsed);
            }
        }
        lastTime = std::chrono::steady_clock::now();
    }

    s->streamRunning.store(false, std::memory_order_release);
}

// ================================================================
//  ⑨ 启动 / 停止 / 查询推流
// ================================================================
extern "C" CAP_API int CapStreamStart(CapSession* session, CapFrameCallback callback, void* userData, int targetFps) {
    if (!session) return CAP_ERR_INVALID_PARAM;
    if (!callback) {
        SetError("callback 为空");
        return CAP_ERR_INVALID_PARAM;
    }

    // v2.0.0: 持 ctlMutex 串行化线程生命周期 — 与并发的
    // CapStreamStop / CapPreviewStart/Stop / CapClose 互斥 (thread 对象竞态 = UB)
    std::lock_guard<std::mutex> ctlLock(session->ctlMutex);

    if (session->streamRunning.load(std::memory_order_acquire)) {
        SetError("该会话已在推流, 请先 CapStreamStop");
        return CAP_ERR_INVALID_PARAM;
    }

    // 确认设备已打开
    {
        std::lock_guard<std::mutex> lock(session->capMutex);
        if (!session->cap) {
            SetError("设备未打开, 请先调用 CapOpen 或 CapOpenURL");
            return CAP_ERR_NOT_OPEN;
        }
    }

    {
        std::lock_guard<std::mutex> lock(session->streamMutex);
        session->streamCallback = callback;
        session->streamUserData = userData;
    }
    session->streamTargetFps.store(targetFps);
    session->streamStopFlag.store(false, std::memory_order_release);
    session->streamRunning.store(true,  std::memory_order_release);

    try {
        session->streamThread = std::thread(StreamLoop, session);
    } catch (...) {
        session->streamRunning.store(false, std::memory_order_release);
        session->streamCallback = nullptr;
        session->streamUserData = nullptr;
        SetError("无法创建抓帧线程");
        return -100;
    }
    return CAP_OK;
}

extern "C" CAP_API int CapStreamStop(CapSession* session) {
    if (!session) return CAP_OK;
    // v2.0.0: 持 ctlMutex — 防止与 Start/Close 并发时 double-join / 赋值竞态
    std::lock_guard<std::mutex> ctlLock(session->ctlMutex);
    if (!session->streamRunning.load(std::memory_order_acquire)) {
        return CAP_OK;
    }
    session->streamStopFlag.store(true, std::memory_order_release);

    if (session->streamThread.joinable()) {
        session->streamThread.join();
    }

    {
        std::lock_guard<std::mutex> lock(session->streamMutex);
        session->streamCallback = nullptr;
        session->streamUserData = nullptr;
    }
    return CAP_OK;
}

extern "C" CAP_API int CapStreamIsRunning(CapSession* session) {
    if (!session) return 0;
    return session->streamRunning.load(std::memory_order_acquire) ? 1 : 0;
}

// ================================================================
//  ⑩ 实时预览窗口 (v1.9.2: 基于 DbgView 全局 GUI 线程)
// ================================================================
//  所有窗口 (DbgView + CapPreview) 共用一个消息泵, 多窗口不互卡。
//  帧来源:
//    - 推流运行中: StreamLoop 直接喂帧 (见 ⑧)
//    - 未推流:     PreviewGrabLoop 自己 read() 喂帧
//  预览窗口同时具备 DbgView 全部交互:
//    十字线坐标 / 左键点击复制坐标 / 左键拖拽选区 / 右键取消 /
//    S 键区域截图 / ESC/Q/X 关闭

// 停止预览: 抓帧线程 + DbgView 窗口
// v2.0.0: 调用方(~CapSession / CapPreviewStop)必须已持有 s->ctlMutex
static void StopPreview(CapSession* s) {
    if (s->previewGrabRunning.load(std::memory_order_acquire)) {
        s->previewGrabRunning.store(false, std::memory_order_release);
        if (s->previewGrabThread.joinable()) s->previewGrabThread.join();
    }
    if (DbgView* pv = s->previewView.exchange(nullptr, std::memory_order_acq_rel)) {
        DbgViewCloseInternal(pv);
    }
}

// 未推流时的预览抓帧线程 (推流时让位给 StreamLoop)
static void PreviewGrabLoop(CapSession* s) {
    // 按源帧率限速 (本地文件 read 不阻塞, 防止倍速播放)
    int delayMs = 30;
    double fps = 0;
    {
        std::lock_guard<std::mutex> lock(s->capMutex);
        if (s->cap) fps = s->cap->get(cv::CAP_PROP_FPS);
    }
    if (fps > 1.0 && fps <= 60.0) delayMs = (int)(1000.0 / fps);
    // 网络实时流 (RTSP 等): read() 本身就按源节奏阻塞出帧,
    // 再额外 sleep 会消费不过来 → 缓冲积压 → 延迟越滚越大 (预览越来越卡)。
    // 本地文件 read 不阻塞, 才需要主动限速。
    if (s->isNetStream) delayMs = 1;

    while (s->previewGrabRunning.load(std::memory_order_acquire)) {
        if (s->streamRunning.load(std::memory_order_acquire)) {
            // 推流线程接管喂帧, 本线程待机
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }
        cv::Mat frame;
        {
            std::lock_guard<std::mutex> lock(s->capMutex);
            if (!s->cap) break;
            s->cap->read(frame);
        }
        if (!frame.empty()) {
            if (DbgView* pv = s->previewView.load(std::memory_order_acquire)) {
                DbgViewSetFrameMat(pv, frame);
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
    }
}

extern "C" CAP_API int CapPreviewStart(CapSession* session, const char* title, int width, int height) {
    if (!session) return CAP_ERR_INVALID_PARAM;

    // v2.0.0: 持 ctlMutex 串行化线程生命周期 (同 CapStreamStart)
    std::lock_guard<std::mutex> ctlLock(session->ctlMutex);

    if (session->previewView.load(std::memory_order_acquire)) {
        SetError("该会话预览窗口已打开, 请先 CapPreviewStop");
        return CAP_ERR_INVALID_PARAM;
    }

    // 确认设备已打开
    {
        std::lock_guard<std::mutex> lock(session->capMutex);
        if (!session->cap) {
            SetError("设备未打开, 请先调用 CapOpen 或 CapOpenURL");
            return CAP_ERR_NOT_OPEN;
        }
    }

    // 基于 DbgView 全局 GUI 线程开窗
    DbgView* view = DbgViewOpenInternal(title && title[0] ? title : "CapPreview", width, height);
    if (!view) {
        SetError(std::string("打开预览窗口失败: ") + DbgViewGetLastError());
        return -100;
    }
    session->previewView.store(view, std::memory_order_release);
    session->previewGrabRunning.store(true, std::memory_order_release);

    try {
        session->previewGrabThread = std::thread(PreviewGrabLoop, session);
    } catch (...) {
        session->previewGrabRunning.store(false, std::memory_order_release);
        DbgViewCloseInternal(view);
        session->previewView.store(nullptr, std::memory_order_release);
        SetError("无法创建预览抓帧线程");
        return -100;
    }
    return CAP_OK;
}

extern "C" CAP_API int CapPreviewStop(CapSession* session) {
    if (!session) return CAP_OK;
    // v2.0.0: 持 ctlMutex — 防止与 Start/Close/StreamStop 并发
    std::lock_guard<std::mutex> ctlLock(session->ctlMutex);
    StopPreview(session);
    return CAP_OK;
}

extern "C" CAP_API int CapPreviewIsRunning(CapSession* session) {
    if (!session) return 0;
    DbgView* pv = session->previewView.load(std::memory_order_acquire);
    if (!pv) return 0;
    return DbgViewIsOpenInternal(pv) ? 1 : 0;
}
