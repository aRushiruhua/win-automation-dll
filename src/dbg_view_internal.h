// ================================================================
//  dbg_view_internal.h — DbgView DLL 内部桥接 (不导出)
//
//  供 capture_ops 等模块把画面送入 DbgView 的全局 GUI 线程,
//  复用同一消息泵 —— 所有 OpenCV 窗口 (DbgView + CapPreview)
//  共存时不会互相卡死。
// ================================================================

#ifndef DBG_VIEW_INTERNAL_H
#define DBG_VIEW_INTERNAL_H

#include "dbg_view_ops.h"
#include <opencv2/opencv.hpp>

// 打开窗口 (title 为 UTF-8), 失败返回 NULL (详见 DbgViewGetLastError)
DbgView* DbgViewOpenInternal(const char* utf8Title, int width, int height);

// 关闭并释放窗口 (NULL 安全, 阻塞 ≤1s 等 GUI 线程销毁)
void DbgViewCloseInternal(DbgView* view);

// 窗口是否存活 (用户按 ESC/Q/X 后为 false)
bool DbgViewIsOpenInternal(DbgView* view);

// 送一帧 (BGR / BGRA 均可, 内部拷贝; 窗口已关则 no-op)
void DbgViewSetFrameMat(DbgView* view, const cv::Mat& frame);

#endif // DBG_VIEW_INTERNAL_H
