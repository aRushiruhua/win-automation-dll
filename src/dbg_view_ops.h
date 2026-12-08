// ================================================================
//  dbg_view_ops.h — 调试查看器 (Debug View)
//
//  通用图像调试窗口, 与采集会话 (CapSession) 解耦, 任意来源的画面都能喂入:
//    - CapStreamStart 回调里的 BGRA 帧 → DbgViewShowBGRA
//    - WGC 窗口/屏幕截图 (BGRA)        → DbgViewShowBGRA
//    - PNG 字节 (文件/WgcCaptureWindowToPNG/找图模板) → DbgViewShowPNG
//
//  窗口交互 (调试核心功能):
//    - 鼠标移动: 十字线 + 实时显示图像坐标和 BGR 像素值
//    - 左键点击: 把 "(x, y)" 复制到剪贴板, 并记录坐标 (DbgViewGetLastClick 查询)
//    - 左键拖拽: 区域选择 (黄色框实时预览), 松开锁定为绿色框,
//                "(x, y, w, h)" 复制到剪贴板 (DbgViewGetLastRegion 查询)
//    - 右键:     取消区域选择
//    - S 键:     保存 PNG 文件 —— 有区域存区域, 无区域存全图
//                (标题_region/full_时间戳.png, 存进程当前目录, 路径可查询)
//    - ESC / Q / 点 X: 关闭窗口
//
//  多窗口: DLL 内所有调试窗口 (DbgView + CapPreview) 共用一个全局
//  GUI 线程和一个消息泵, 开任意多个窗口不会互相卡死。
//
//  坐标精度: 显示线程自己做 letterbox 缩放 (保持宽高比), 鼠标坐标精确
//  反算为原始图像坐标, 与窗口拖拽大小无关。
//
//  会话模型: DbgView* 是不透明句柄, DbgViewOpen 创建 → 喂帧/查询 →
//  DbgViewClose 释放。可同时开多个窗口, 标题必须唯一 (OpenCV 按标题索引窗口)。
//
//  编译要求: Windows 7+, C++17
// ================================================================

#ifndef DBG_VIEW_OPS_H
#define DBG_VIEW_OPS_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

// ================================================================
//  导出宏
// ================================================================
#ifdef DBG_VIEW_OPS_EXPORTS
#define DBG_API __declspec(dllexport)
#else
#define DBG_API __declspec(dllimport)
#endif

// ================================================================
//  错误码
// ================================================================
#define DBG_OK                  0
#define DBG_ERR_INVALID_PARAM   -1   // 参数非法（含 view 为 NULL）
#define DBG_ERR_NOT_RUNNING     -2   // 窗口已关闭
#define DBG_ERR_DECODE_FAILED   -3   // PNG 解码失败
#define DBG_ERR_BUFFER_TOO_SMALL -4  // 缓冲区不足（所需大小已写入）
#define DBG_ERR_ENCODE_FAILED   -5   // PNG 编码失败

// ================================================================
//  句柄 (不透明指针)
// ================================================================
typedef struct DbgView DbgView;

// ================================================================
//  ① 打开 / 关闭
// ================================================================

/*
 * DbgViewOpen
 *   打开调试查看器窗口, 立即返回 (窗口由后台线程驱动)。
 *
 * 参数:
 *   title  - 窗口标题 (UTF-8, 可中文; 多个窗口标题必须唯一!)
 *   width  - 窗口初始宽 (<=0 用 640)
 *   height - 窗口初始高 (<=0 用 480)
 *
 * 返回: 非 NULL 成功; NULL 失败 (DbgViewGetLastError)
 *
 * 打开后窗口空白, 直到第一次喂帧 (ShowBGRA / ShowPNG)。
 */
DBG_API DbgView* DbgViewOpen(const char* title, int width, int height);

/*
 * DbgViewClose
 *   关闭窗口并释放句柄 (阻塞等待窗口线程退出, ≤几十毫秒)。
 *   传 NULL 安全 (no-op)。调用后指针失效。
 */
DBG_API int DbgViewClose(DbgView* view);

/*
 * DbgViewIsRunning
 *   窗口是否仍打开 (未 Close 且用户没按 ESC/Q/点 X)。
 *   返回: 1=打开, 0=关闭/句柄无效
 */
DBG_API int DbgViewIsRunning(DbgView* view);

// ================================================================
//  ② 喂帧 (线程安全, 非阻塞, 只保留最新帧)
// ================================================================

/*
 * DbgViewShowBGRA
 *   推送一帧 BGRA 画面 (与 CapStreamStart 回调 / WGC 截图格式一致)。
 *   bgra: B,G,R,A 每像素4字节, stride = width*4, top-down
 */
DBG_API int DbgViewShowBGRA(DbgView* view, const uint8_t* bgra, int width, int height);

/*
 * DbgViewShowPNG
 *   推送一张 PNG 图片字节 (任意来源: 文件 / WgcCaptureWindowToPNG / 模板图)。
 */
DBG_API int DbgViewShowPNG(DbgView* view, const uint8_t* png, int size);

// ================================================================
//  ③ 交互查询
// ================================================================

/*
 * DbgViewGetLastClick
 *   查询最近一次左键点击的图像坐标 (点击同时已自动复制到剪贴板)。
 *   outX/outY: [输出] 图像坐标
 *   返回: 1=有过点击, 0=尚未点击/句柄无效
 */
DBG_API int DbgViewGetLastClick(DbgView* view, int* outX, int* outY);

/*
 * DbgViewGetLastRegion
 *   查询最近一次左键拖拽选定的区域 (图像坐标, 右键取消后返回 0)。
 *   选择完成时 "(x, y, w, h)" 已自动复制到剪贴板。
 *   outX/outY/outW/outH: [输出] 区域
 *   返回: 1=有区域, 0=无区域/句柄无效
 */
DBG_API int DbgViewGetLastRegion(DbgView* view, int* outX, int* outY, int* outW, int* outH);

/*
 * DbgViewSnapshotPNG
 *   取当前显示的原始帧 (无十字线叠加) 编码为 PNG 写入调用者缓冲区。
 *   输出格式与 FindImageOneFromMemory 等找图接口输入一致。
 *   inoutPngSize: [输入] 缓冲区大小 / [输出] 实际字节数
 */
DBG_API int DbgViewSnapshotPNG(DbgView* view, uint8_t* outPng, int* inoutPngSize);

/*
 * DbgViewSnapshotRegionPNG
 *   取选定区域的 PNG —— 有区域返回区域截图 (可直接做找图模板),
 *   无区域退回全图。参数语义同 DbgViewSnapshotPNG。
 */
DBG_API int DbgViewSnapshotRegionPNG(DbgView* view, uint8_t* outPng, int* inoutPngSize);

/*
 * DbgViewGetLastSavePath
 *   查询最近一次 S 键保存的 PNG 文件完整路径。
 *   返回静态字符串 (下次保存前有效); 未保存过返回 ""。
 */
DBG_API const char* DbgViewGetLastSavePath(DbgView* view);

// ================================================================
//  ④ 错误查询 (线程局部, 取最后一次操作)
// ================================================================
DBG_API const char* DbgViewGetLastError(void);

#ifdef __cplusplus
}
#endif

#endif // DBG_VIEW_OPS_H
