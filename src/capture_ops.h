// ================================================================
//  capture_ops.h — 视频采集设备捕获接口
//  （采集卡 / OBS虚拟摄像头 / 普通摄像头 / RTSP-网络流 / 本地视频文件）
//
//  会话模型 (v1.9.0 重构):
//    CapSession* 是不透明句柄, 每次 CapOpen/CapOpenURL 返回一个独立句柄,
//    支持一个进程同时打开 N 个流/设备, 互不干扰; 用完必须 CapClose 释放。
//
//  打开方式:
//    1. 本地设备 (采集卡/摄像头) —— CapOpen(deviceIndex, ...)
//       通过 Media Foundation 枚举, OpenCV VideoCapture(CAP_MSMF/DSHOW) 抓帧
//    2. URL 流 (RTSP/RTMP/HTTP/MP4) —— CapOpenURL(url, ...)
//       走 OpenCV CAP_FFMPEG 后端 (网络流) 或 CAP_MSMF (本地文件), 依赖
//       opencv_videoio_ffmpeg4100_64.dll
//
//  取流方式:
//    a. 同步单帧: CapGrabFrame / CapGrabFrameToPNG  (Go 端轮询调用)
//    b. 实时推流: CapStreamStart(session, callback, ...) (DLL 后台线程, 事件驱动回调)
//       每抓到一帧调 Go 注册的回调, 适合 RTSP/采集卡实时流, 最低延迟
//       每个会话独立的回调线程, N 个流可并发 N 个回调
//
//  典型场景:
//    路径A: 采集卡 → CapOpen → CapStreamStart(s1, cb1, ...)
//    路径B: OBS 虚拟摄像头 → CapOpen → CapStreamStart(s2, cb2, ...)
//    路径C: IP 摄像头/RTSP → CapOpenURL → CapStreamStart(s3, cb3, ...)
//    三路可同时开, 各自独立回调
//
//  编译要求: Windows 7+, C++17
//  依赖: mf.lib, mfplat.lib, ole32.lib
//         + opencv_videoio_ffmpeg4100_64.dll (RTSP/网络流所需, 已由 CMake 自动复制)
// ================================================================

#ifndef CAPTURE_OPS_H
#define CAPTURE_OPS_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

// ================================================================
//  导出宏
// ================================================================
#ifdef CAPTURE_OPS_EXPORTS
#define CAP_API __declspec(dllexport)
#else
#define CAP_API __declspec(dllimport)
#endif

// ================================================================
//  错误码（与现有 DLL 约定一致：0=成功，负数=失败）
// ================================================================
#define CAP_OK                    0
#define CAP_ERR_NOT_OPEN          -1   // 句柄未打开/无效
#define CAP_ERR_OPEN_FAILED       -2   // 打开设备失败（索引越界/被占用）
#define CAP_ERR_GRAB_FAILED       -3   // 抓帧失败（信号丢失/设备断开）
#define CAP_ERR_BUFFER_TOO_SMALL  -4   // 缓冲区不足（尺寸参数已写入所需值）
#define CAP_ERR_ENUM_FAILED       -5   // 枚举设备失败
#define CAP_ERR_INVALID_PARAM     -6   // 参数非法（含 session 为 NULL）
#define CAP_ERR_ENCODE_FAILED     -7   // PNG 编码失败

// ================================================================
//  会话句柄 (不透明指针)
// ================================================================
//  CapSession 是 DLL 内部结构体, 调用方只能拿到指针, 不能解引用。
//  生命周期: CapOpen/CapOpenURL 创建 → 各种操作 → CapClose 释放。
//  NULL 表示失败或已关闭。
#ifdef __cplusplus
typedef struct CapSession CapSession;
#else
typedef struct CapSession CapSession;
#endif

// ================================================================
//  像素格式
// ================================================================
// CapGrabFrame 输出 BGRA (与 WGC 模块一致):
//   pixels[0]=B, pixels[1]=G, pixels[2]=R, pixels[3]=A
//   stride = width * 4, top-down（第一行是画面顶部）

// ================================================================
//  ① 枚举视频输入设备（与 session 无关, 全局）
// ================================================================

/*
 * CapEnumDevices
 *   枚举所有视频输入设备（采集卡、OBS虚拟摄像头、摄像头）。
 *
 * 参数:
 *   outNames  - [输出] 设备名列表，格式 "名字1\n名字2\n..."（UTF-8，NUL结尾）
 *               传 NULL 表示只查询数量（配合 outCount）
 *   bufSize   - outNames 缓冲区字节数
 *   outCount  - [输出] 设备总数
 *
 * 返回:
 *   0                         - 成功
 *   CAP_ERR_BUFFER_TOO_SMALL  - 缓冲区装不下所有名字（outCount 已写入设备数）
 *   其他负数                  - 见错误码
 *
 * 注意:
 *   - 设备名顺序 = CapOpen 的 deviceIndex 顺序
 *   - OBS 需先点"启动虚拟摄像头"，设备列表里才会出现 "OBS Virtual Camera"
 *   - 同一设备同时只能被一个 CapSession 占用（OBS 与本程序互斥）
 */
CAP_API int CapEnumDevices(char* outNames, int bufSize, int* outCount);

// ================================================================
//  ② 打开 / 关闭会话
// ================================================================

/*
 * CapOpen
 *   按索引打开视频设备, 返回新的会话句柄。
 *
 * 参数:
 *   deviceIndex - 设备索引（对应 CapEnumDevices 的顺序，0 起）
 *   width       - 期望分辨率宽（<=0 用设备默认）
 *   height      - 期望分辨率高（<=0 用设备默认）
 *   fps         - 期望帧率（<=0 用设备默认）
 *
 * 返回:
 *   非 NULL - 成功, 会话句柄 (用完调 CapClose 释放)
 *   NULL    - 失败 (CapGetLastError 取描述)
 *
 * 注意:
 *   - 同一设备同一时刻只能被一个 CapSession 占用（OBS 等外部程序同理）
 *   - 首次打开约需 0.5~2 秒（设备协商格式），属正常现象
 *   - 一个进程可同时打开多个不同设备, 各自独立句柄
 */
CAP_API CapSession* CapOpen(int deviceIndex, int width, int height, int fps);

/*
 * CapOpenURL
 *   按 URL 打开视频流, 返回新的会话句柄。
 *   支持 RTSP / RTMP / HTTP / 本地视频文件 等。
 *
 * 参数:
 *   url        - 流地址，UTF-8 编码，例如:
 *                  "rtsp://admin:pass@192.168.1.100:554/Streaming/Channels/101"
 *                  "rtmp://example.com/live/stream"
 *                  "http://example.com/stream.m3u8"
 *                  "C:\\videos\\test.mp4"  或 "C:/videos/test.mp4"
 *   width      - 期望宽 (<=0 不强制)
 *   height     - 期望高 (<=0 不强制)
 *   fps        - 期望帧率 (<=0 不强制)
 *   transport  - RTSP 传输方式: 0=自动(UDP), 1=TCP(抗丢包推荐), 2=UDP
 *
 * 返回:
 *   非 NULL - 成功, 会话句柄
 *   NULL    - 失败
 *
 * 注意:
 *   - 网络流走 CAP_FFMPEG, 本地文件优先 CAP_MSMF (Windows 原生)
 *   - 一个进程可同时打开多个不同 URL, 各自独立句柄
 *   - URL 流的首次 read 会等待 I 帧，可能延迟 0.5~3 秒
 */
CAP_API CapSession* CapOpenURL(const char* url, int width, int height, int fps, int transport);

/*
 * CapClose
 *   关闭会话, 释放设备/流并销毁句柄。
 *   如果该会话正在推流 (CapStreamStart 未停), 会自动先 CapStreamStop。
 *   传 NULL 安全 (no-op)。
 *   调用后 session 指针失效, 不可再用。
 */
CAP_API void CapClose(CapSession* session);

// ================================================================
//  ③ 抓帧
// ================================================================

/*
 * CapGetFrameSize
 *   查询当前会话画面尺寸（不抓帧）。
 *   返回 0=成功。
 */
CAP_API int CapGetFrameSize(CapSession* session, int* outWidth, int* outHeight);

/*
 * CapGrabFrame
 *   抓取一帧当前画面，输出 BGRA。
 *
 * 参数:
 *   session    - 会话句柄
 *   outBuffer  - 调用者预分配的 BGRA 缓冲区
 *   bufferSize - outBuffer 大小（字节），必须 >= width*height*4
 *   outWidth   - [输出] 实际图像宽度
 *   outHeight  - [输出] 实际图像高度
 *
 * 返回:
 *   0                         - 成功
 *   CAP_ERR_BUFFER_TOO_SMALL  - 缓冲区不够（outWidth/outHeight 已写入所需尺寸）
 *   其他负数                  - 见错误码
 *
 * 注意: 与 CapStreamStart 共用同一 session 时, 两者会互斥抢帧, 建议二选一。
 */
CAP_API int CapGrabFrame(
        CapSession* session,
        uint8_t*    outBuffer,
        int         bufferSize,
        int*        outWidth,
        int*        outHeight
);

/*
 * CapGrabFrameToPNG
 *   抓取一帧并编码为 PNG 写入调用者缓冲区。
 *   输出与 FindImageOneFromMemory 等找图接口输入格式完全一致，可直接喂入。
 *
 * 参数:
 *   session      - 会话句柄
 *   outPngBuffer  - 调用者预分配的 PNG 缓冲区
 *   inoutPngSize  - [输入] 缓冲区大小 / [输出] 实际 PNG 字节数
 *                   （缓冲不足时写入所需大小，返回 CAP_ERR_BUFFER_TOO_SMALL）
 *
 * 返回:
 *   0=成功, <0=失败。
 */
CAP_API int CapGrabFrameToPNG(
        CapSession* session,
        uint8_t*    outPngBuffer,
        int*        inoutPngSize
);

// ================================================================
//  ④ 错误查询（全局, 单一字符串, 取最后一次操作的错误）
// ================================================================

/*
 * CapGetLastError
 *   获取最后一次捕获操作的详细错误信息。
 *   返回静态字符串指针。线程局部存储, 各线程独立。
 */
CAP_API const char* CapGetLastError(void);

// ================================================================
//  ⑤ 实时回调推流
// ================================================================
//  每个 CapSession 启动独立的后台线程, 持续 read() 并回调。
//  N 个 session 可并发 N 个回调线程, 互不干扰。

// 帧回调函数原型
//   bgra      - BGRA 像素数据指针（DLL 拥有，回调返回前有效，请立即拷贝）
//   width     - 画面宽度
//   height    - 画面高度
//   userData  - 由 CapStreamStart 调用者透传的不透明指针
//   返回值    - 0=继续推送, 非0=请求停止（线程会自动退出）
typedef int (*CapFrameCallback)(const uint8_t* bgra, int width, int height, void* userData);

/*
 * CapStreamStart
 *   为指定 session 启动后台抓帧线程，按 targetFps 限制推送频率。
 *
 * 参数:
 *   session    - 会话句柄
 *   callback   - 帧回调函数指针（Go 端用 syscall.NewCallback 注册）
 *   userData   - 透传给回调的不透明指针（Go 侧通常传 0 或 *Session 指针）
 *   targetFps  - 目标推送帧率（0=不限速，按设备最大帧率推送）
 *
 * 返回:
 *   0=成功, <0=失败（句柄无效或该 session 已在推流）
 *
 * 注意:
 *   - 同一 session 同时只能有一个推流线程, 但不同 session 可并发
 *   - 回调在 DLL 的 C 线程中被调用，不要做长时间阻塞操作
 *   - 回调内必须拷贝 BGRA 数据到自己内存，DLL 会在下一帧复用缓冲
 *   - Go 侧建议在回调中把数据塞进 buffered channel, 由消费协程处理
 *   - 若回调返回非 0，线程会自动停止
 *   - 调 CapClose 会自动先停推流
 */
CAP_API int CapStreamStart(CapSession* session, CapFrameCallback callback, void* userData, int targetFps);

/*
 * CapStreamStop
 *   停止指定 session 的推流线程，阻塞等待线程退出（最多等一帧时间）。
 *   可安全重复调用。传 NULL 安全 (no-op)。
 */
CAP_API int CapStreamStop(CapSession* session);

/*
 * CapStreamIsRunning
 *   查询指定 session 是否处于推流状态。
 *   返回: 1=运行, 0=停止/句柄无效
 */
CAP_API int CapStreamIsRunning(CapSession* session);

// ================================================================
//  ⑥ 实时预览窗口 (调试用, DLL 内部原生窗口)
// ================================================================
//  在 DLL 内部用 OpenCV HighGUI 弹出原生窗口, 实时显示本 session 的画面,
//  Go 端零开销 —— 不需要收帧、不需要自己画 UI, 方便观察采集/推流效果。
//
//  帧来源:
//    - 推流运行中 (CapStreamStart): 复用推流线程抓的帧, 预览不额外抢帧
//    - 未推流: 预览线程自己持续 read() 抓帧

/*
 * CapPreviewStart
 *   为指定 session 打开实时预览窗口。
 *
 * 参数:
 *   session - 会话句柄
 *   title   - 窗口标题 (UTF-8, 可中文; NULL/空串用默认 "CapPreview";
 *             不同 session 请用不同标题, 否则窗口名冲突)
 *   width   - 窗口初始宽 (<=0 用画面原始尺寸)
 *   height  - 窗口初始高 (<=0 用画面原始尺寸)
 *
 * 返回:
 *   0=成功, <0=失败（句柄无效/未打开/已在预览/线程创建失败）
 *
 * 注意:
 *   - 窗口可拖拽自由调整大小 (WINDOW_NORMAL)
 *   - 在窗口内按 ESC 或 Q、或直接点 X 关闭, 均会自动停止预览
 *   - 同一 session 同时只能有一个预览窗口
 *   - 与 CapStreamStart 可同时开启, 预览复用推流帧, 互不抢帧
 *   - 调 CapClose 会自动先关预览窗口
 */
CAP_API int CapPreviewStart(CapSession* session, const char* title, int width, int height);

/*
 * CapPreviewStop
 *   关闭指定 session 的预览窗口（阻塞等待窗口销毁）。
 *   可安全重复调用。传 NULL 安全 (no-op)。
 */
CAP_API int CapPreviewStop(CapSession* session);

/*
 * CapPreviewIsRunning
 *   查询指定 session 的预览窗口是否正在显示。
 *   返回: 1=显示中, 0=关闭/句柄无效
 */
CAP_API int CapPreviewIsRunning(CapSession* session);

#ifdef __cplusplus
}
#endif

#endif // CAPTURE_OPS_H
