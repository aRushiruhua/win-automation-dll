// ================================================================
//  wgc_capture.h — Windows Graphics Capture 截图接口
//  编译要求: Windows 10 1903+ (SDK 10.0.18362+)
//  依赖: d3d11.lib, dxgi.lib, windows.graphics.capture.interop.h
// ================================================================

#ifndef WGC_CAPTURE_H
#define WGC_CAPTURE_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

// ================================================================
//  导出宏
// ================================================================
#ifdef WGC_CAPTURE_EXPORTS
#define WGC_API __declspec(dllexport)
#else
#define WGC_API __declspec(dllimport)
#endif

// ================================================================
//  错误码（与现有 DLL 约定一致：0=成功，负数=失败）
// ================================================================
#define WGC_OK                    0
#define WGC_ERR_NOT_INITIALIZED  -1
#define WGC_ERR_NO_DEVICE        -2
#define WGC_ERR_NO_WINDOW        -3
#define WGC_ERR_NO_MONITOR       -4
#define WGC_ERR_CAPTURE_FAILED   -5
#define WGC_ERR_BUFFER_TOO_SMALL -6
#define WGC_ERR_TIMEOUT          -7
#define WGC_ERR_PICKER_CANCELLED -8

// ================================================================
//  像素格式
// ================================================================
// 始终输出 BGRA (与现有 CaptureScreen/CaptureWindow 一致)
//   pixels[0]=B, pixels[1]=G, pixels[2]=R, pixels[3]=A
//   stride = width * 4
//   top-down (第一行是图像顶部)

// ================================================================
//  ① 初始化 — 创建 D3D11 设备和 WGC 全局上下文（进程内只调一次）
// ================================================================

/*
 * WgcInit
 *   初始化 WGC 子系统，创建 D3D11Device。
 *   返回 0=成功，<0=失败。
 *
 *   必须在任何截图调用之前执行，程序退出时调用 WgcShutdown。
 */
WGC_API int WgcInit(void);

/*
 * WgcShutdown
 *   释放 WGC 全局资源。
 */
WGC_API void WgcShutdown(void);

// ================================================================
//  ② 窗口截图 — 按 HWND 捕获指定窗口
// ================================================================

/*
 * WgcCaptureWindow
 *   捕获指定窗口 (hwnd) 的当前画面。
 *
 * 参数:
 *   hwnd         - 目标窗口句柄 (Win32 HWND)
 *   outBuffer    - 调用者预分配的 BGRA 缓冲区
 *   bufferSize   - outBuffer 大小（字节），必须 >= width*height*4
 *   outWidth     - [输出] 图像宽度（像素）
 *   outHeight    - [输出] 图像高度（像素）
 *   timeoutMs    - 等待新帧超时（毫秒），填 0 拿当前帧不等待
 *
 * 返回:
 *   0            - 成功，outBuffer 已填充 BGRA 数据
 *   WGC_ERR_BUFFER_TOO_SMALL - 缓冲区不够（outWidth/outHeight 已写入所需尺寸）
 *   其他负数      - 见错误码
 *
 * 注意:
 *   - 窗口必须可见且有画面，否则返回超时
 *   - 首次调用时会为该窗口创建 CaptureSession（内部缓存），
 *     后续同一 hwnd 复用 session（窗口关闭后 session 自动释放）
 */
WGC_API int WgcCaptureWindow(
    void*       hwnd,        // HWND
    uint8_t*    outBuffer,   // 预分配 BGRA 缓冲区
    int         bufferSize,  // 缓冲区字节数
    int*        outWidth,    // [输出] 宽度
    int*        outHeight,   // [输出] 高度
    int         timeoutMs    // 超时毫秒
);

// ================================================================
//  ③ 显示器截图 — 按 HMONITOR 捕获指定显示器
// ================================================================

/*
 * WgcCaptureMonitor
 *   捕获指定显示器的当前画面。
 *
 * 参数:
 *   hMonitor     - 显示器句柄 (Win32 HMONITOR)，传 NULL 表示主显示器
 *   outBuffer    - 同上
 *   bufferSize   - 同上
 *   outWidth     - [输出] 宽度
 *   outHeight    - [输出] 高度
 *   timeoutMs    - 超时毫秒
 *
 * 返回:
 *   同上
 */
WGC_API int WgcCaptureMonitor(
    void*       hMonitor,    // HMONITOR (NULL=主屏)
    uint8_t*    outBuffer,
    int         bufferSize,
    int*        outWidth,
    int*        outHeight,
    int         timeoutMs
);

// ================================================================
//  ④ 快捷函数 — 自动分配 + 编码 = 省去 Go 侧反复拷贝
// ================================================================

/*
 * WgcCaptureWindowToPNG
 *   捕获指定窗口，内部编码为 PNG 写入调用者缓冲区。
 *   与现有 FindImageFromBytes 的输入格式完全一致，可直接喂入。
 *
 * 返回 0=成功, <0=失败。
 */
WGC_API int WgcCaptureWindowToPNG(
    void*       hwnd,
    uint8_t*    outPngBuffer,
    int*        inoutPngSize,  // [输入] 缓冲区大小 / [输出] 实际 PNG 大小
    int         timeoutMs
);

/*
 * WgcCaptureMonitorToPNG
 *   同上，按显示器捕获并编码 PNG。
 */
WGC_API int WgcCaptureMonitorToPNG(
    void*       hMonitor,
    uint8_t*    outPngBuffer,
    int*        inoutPngSize,
    int         timeoutMs
);

// ================================================================
//  ⑤ 信息查询
// ================================================================

/*
 * WgcGetWindowSize
 *   查询指定窗口的画面尺寸（不截图，仅获取宽高）。
 *   窗口最小化/不可见时返回失败。
 *
 * 返回 0=成功。
 */
WGC_API int WgcGetWindowSize(void* hwnd, int* outWidth, int* outHeight);

/*
 * WgcIsSupported
 *   检查当前系统是否支持 WGC（Win10 1903+）。
 *   返回 1=支持, 0=不支持。
 */
WGC_API int WgcIsSupported(void);

/*
 * WgcGetLastError
 *   获取最后一次 WGC 操作的详细错误信息。
 *   返回静态字符串指针（线程安全）。
 */
WGC_API const char* WgcGetLastError(void);

#ifdef __cplusplus
}
#endif

#endif // WGC_CAPTURE_H
