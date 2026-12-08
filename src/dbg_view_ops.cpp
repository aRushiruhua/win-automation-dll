// ================================================================
//  dbg_view_ops.cpp — 调试查看器实现 (v2, 全局单 GUI 线程架构)
//
//  v1 问题: 每个窗口独立线程各自 waitKey → OpenCV HighGUI 内部
//  全局锁争抢, N 个窗口卡死 N-1 个。
//
//  v2 架构:
//    - DLL 内只有一个全局 GUI 线程, 所有 DbgView 窗口都创建在
//      该线程上, waitKey 只调用一次, 一个消息泵服务所有窗口。
//    - 喂帧线程只写帧槽 (mutex), GUI 线程拉取最新帧自绘 letterbox
//      后 imshow —— 坐标与原始图像像素精确互逆。
//    - 通过 SetWindowLongPtr 子类化 OpenCV 窗口, 拦截
//      WM_MOUSEMOVE / WM_LBUTTONDOWN / WM_LBUTTONUP / WM_RBUTTONDOWN
//      / WM_CHAR / WM_KEYDOWN / WM_CLOSE —— 键盘鼠标事件精确到
//      每个窗口 (waitKey 无法区分按键属于哪个窗口)。
//
//  交互:
//    鼠标移动  → 十字线 + "(x, y) B:.. G:.. R:.."
//    左键点击  → "(x, y)" 复制到剪贴板 + GetLastClick 查询
//    左键拖拽  → 区域选择 (黄色框 + 实时尺寸), 松开后绿色框锁定,
//                "(x, y, w, h)" 复制到剪贴板 + GetLastRegion 查询
//    右键      → 取消区域选择
//    S 键      → 有区域: 保存区域 PNG; 无区域: 保存全图
//    ESC/Q/X  → 关闭窗口 (由 GUI 线程统一销毁)
//
//  窗口结构 (关键!):
//    cvGetWindowHandle 返回的是 "HighGUI class" 客户区【子窗口】,
//    带标题栏/接收键盘焦点/收 WM_CLOSE 的是 "Main HighGUI class"
//    【顶层框架】。键盘消息发给焦点窗口(=顶层框架), 鼠标按光标
//    位置路由(=子窗口)。因此必须【两个窗口都子类化】:
//      子窗口 → 鼠标 (移动/点击/拖拽/右键)
//      根窗口 → 键盘 (WM_KEYDOWN/WM_CHAR) + WM_CLOSE (X 按钮)
//    只子类化子窗口时键盘/关闭消息永远不达 —— 这是 v2.0~v2.2 中
//    "S/ESC 无效" 问题的根因。
// ================================================================

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <windowsx.h>   // GET_X_LPARAM / GET_Y_LPARAM
#include <imm.h>        // ImmAssociateContext (禁用输入法)
#pragma comment(lib, "imm32.lib")
#endif

#define DBG_VIEW_OPS_EXPORTS
#include "dbg_view_ops.h"

#include <opencv2/opencv.hpp>
#include <opencv2/highgui/highgui_c.h>   // cvGetWindowHandle

#include <mutex>
#include <thread>
#include <atomic>
#include <chrono>
#include <string>
#include <vector>
#include <algorithm>
#include <cstdio>
#include <cstring>

// ================================================================
//  内部结构
// ================================================================
struct DbgView {
    std::string        winName;       // 窗口标题 (本地 ANSI 编码)
    int                initW = 640, initH = 480;

    // 生命周期
    std::atomic<bool>  running{false};         // 窗口存活 (IsRunning)
    std::atomic<bool>  windowCreated{false};
    std::atomic<bool>  closeRequested{false};  // 请求关闭 (API 或用户 ESC/Q/X)
    std::atomic<bool>  windowDestroyed{false}; // GUI 线程已完成销毁
    std::atomic<bool>  dirty{true};            // 需要重画

    // 帧槽 (喂帧线程 → GUI 线程)
    std::mutex         frameMutex;
    cv::Mat            frame;                  // 最新原始帧 (BGR 3ch / BGRA 4ch)
    uint64_t           frameSeq = 0;

    // 共享交互状态 (GUI 线程写[uiMutex], 外部线程读)
    std::mutex         uiMutex;
    bool               hasClick = false;
    int                clickX = 0, clickY = 0;
    bool               hasRegion = false;
    int                regX = 0, regY = 0, regW = 0, regH = 0;
    std::string        lastSavePath;

    // GUI 线程私有 (WndProc + 主循环, 单线程无竞争)
    HWND               hwnd = nullptr;        // "HighGUI class" 客户区子窗口 (鼠标)
    HWND               rootHwnd = nullptr;    // "Main HighGUI class" 顶层框架 (键盘/关闭/标题栏)
    WNDPROC            origProc = nullptr;    // 子窗口原 WndProc
    WNDPROC            origRootProc = nullptr; // 根窗口原 WndProc
    cv::Mat            canvasBase;             // letterbox 后的无叠加画面
    int                lastCW = 0, lastCH = 0;
    uint64_t           baseSeq = (uint64_t)-1;
    double             mapScale = 1.0;
    int                mapOffX = 0, mapOffY = 0, mapImgW = 0, mapImgH = 0;
    bool               firstDraw = true;
    uint64_t          lastKeyMs = 0;             // 按键去重 (三路接收共用)
    bool               inSizeHandler = false;    // WM_SIZE 重入保护
    // 鼠标/拖拽
    bool               hasMouseG = false;
    int                curX = 0, curY = 0;
    bool               lDown = false, dragging = false;
    int                downX = 0, downY = 0;
    bool               hasRegionG = false;
    int                rX = 0, rY = 0, rW = 0, rH = 0;
};

// ---- 全局 GUI 线程 (所有窗口共用一个消息泵, 修复多窗口互卡) ----
static std::mutex            g_guiMutex;       // 保护 g_views
static std::vector<DbgView*> g_views;
static std::thread           g_guiThread;
static std::atomic<bool>     g_guiRunning{false};

#define DBG_PROP_NAME "DBGVIEW_PTR"

// ================================================================
//  错误信息 (线程局部)
// ================================================================
static thread_local std::string g_dbgError;
static void DbgSetError(const std::string& msg) { g_dbgError = msg; }

// UTF-8 → 本地 ANSI (OpenCV Win32 窗口标题用 ANSI)
static std::string DbgUtf8ToNative(const char* utf8) {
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

// 本地 ANSI → UTF-8 (回传给 Go 的路径等字符串用 UTF-8, 避免 Go 侧打印乱码)
static std::string DbgNativeToUtf8(const char* ansi) {
    if (!ansi || !ansi[0]) return std::string();
    int wlen = MultiByteToWideChar(CP_ACP, 0, ansi, -1, nullptr, 0);
    if (wlen <= 0) return ansi;
    std::wstring wide((size_t)wlen - 1, L'\0');
    MultiByteToWideChar(CP_ACP, 0, ansi, -1, &wide[0], wlen);
    int ulen = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (ulen <= 0) return ansi;
    std::string out((size_t)ulen - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, &out[0], ulen, nullptr, nullptr);
    return out;
}

// 文本写入剪贴板 — 异步版 (在独立线程执行)
// 不能在 GUI 线程同步调 OpenClipboard: 剪贴板被其他进程占用时会把
// GUI 线程整个挂死 → 窗口无响应 (点击不激活/键盘失效/一直转圈圈)。
// 文本按值捕获进线程, 不引用任何 DbgView 内存, 无生命周期问题。
static void DbgCopyToClipboardAsync(std::string text) {
    std::thread([text]() {
        bool opened = false;
        for (int i = 0; i < 5 && !opened; i++) {   // 重试 5 次 (每次 100ms)
            opened = OpenClipboard(NULL) != FALSE;
            if (!opened) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (!opened) return;                       // 彻底拿不到就算了, 绝不阻塞 GUI
        EmptyClipboard();
        size_t len = text.size() + 1;
        HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, len);
        if (h) {
            void* p = GlobalLock(h);
            if (p) {
                memcpy(p, text.c_str(), len);
                GlobalUnlock(h);
                SetClipboardData(CF_TEXT, h);
            } else {
                GlobalFree(h);
            }
        }
        CloseClipboard();
    }).detach();
}

// ================================================================
//  坐标换算 (GUI 线程): 客户区坐标 → 原始图像坐标
// ================================================================
static void DbgClientToImage(DbgView* v, int cx, int cy, int& ix, int& iy) {
    // 边缘对齐线性映射: 显示区首/末像素精确对应图像首/末像素。
    // 左上角 → (0,0), 右下角 → (W-1, H-1), 中间按比例。
    // (截断除法和像素中心映射在非整数倍缩放下都会丢边缘: 0 变 1, 1439 变 1438)
    int dw = (int)(v->mapImgW * v->mapScale + 0.5);
    int dh = (int)(v->mapImgH * v->mapScale + 0.5);
    if (dw <= 1 || dh <= 1) {
        ix = 0; iy = 0;
    } else {
        ix = (int)(0.5 + (double)(cx - v->mapOffX) / (dw - 1) * (v->mapImgW - 1));
        iy = (int)(0.5 + (double)(cy - v->mapOffY) / (dh - 1) * (v->mapImgH - 1));
    }
    ix = std::max(0, std::min(v->mapImgW - 1, ix));
    iy = std::max(0, std::min(v->mapImgH - 1, iy));
}

// ================================================================
//  S 键保存 (GUI 线程): 有区域存区域, 无区域存全图
// ================================================================
static void DbgSaveSnapshot(DbgView* v) {
    cv::Mat local;
    {
        std::lock_guard<std::mutex> l(v->frameMutex);
        if (v->frame.empty()) return;
        local = v->frame.clone();
    }

    bool useRegion = v->hasRegionG;
    cv::Mat save = local;
    if (useRegion) {
        int rx = std::max(0, std::min(v->rX, local.cols - 1));
        int ry = std::max(0, std::min(v->rY, local.rows - 1));
        int rw = std::max(1, std::min(v->rW, local.cols - rx));
        int rh = std::max(1, std::min(v->rH, local.rows - ry));
        save = local(cv::Rect(rx, ry, rw, rh)).clone();
    }

    SYSTEMTIME st; GetLocalTime(&st);
    char name[MAX_PATH];
    snprintf(name, sizeof(name), "%s_%s_%04d%02d%02d_%02d%02d%02d.png",
             v->winName.c_str(), useRegion ? "region" : "full",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);

    // 拼绝对路径 (进程当前目录), GetLastSavePath 返回可直接定位的完整路径
    char cwd[MAX_PATH];
    std::string abs = name;
    DWORD n = GetCurrentDirectoryA(sizeof(cwd), cwd);
    if (n > 0 && n < sizeof(cwd)) abs = std::string(cwd) + "\\" + name;

    try {
        if (cv::imwrite(abs, save)) {
            std::lock_guard<std::mutex> l(v->uiMutex);
            v->lastSavePath = abs;
        }
    } catch (...) {}
}

// ---- 前置声明 (实现见下) ----
static void DbgBuildCanvas(DbgView* v, const cv::Mat& local, int cw, int ch, uint64_t seq);
static void DbgDrawOverlay(DbgView* v, cv::Mat& disp, const cv::Mat& local);
static void DbgRepaintNow(DbgView* v, int cw, int ch);

// 按键去重: WM_KEYDOWN / WM_CHAR / 异步轮询三路接收同一按键,
// 400ms 内只处理一次 (物理按下一次通常产生 2~3 条消息)
static bool DbgKeyDebounce(DbgView* v) {
    uint64_t now = GetTickCount64();
    if (now - v->lastKeyMs < 400) return false;
    v->lastKeyMs = now;
    return true;
}

// 鼠标跟踪公共逻辑 (客户区坐标)
static void DbgTrackMouse(DbgView* v, int cx, int cy) {
    if (v->mapImgW <= 0) return;
    int ix, iy;
    DbgClientToImage(v, cx, cy, ix, iy);
    v->hasMouseG = true; v->curX = ix; v->curY = iy;
    if (v->lDown && (std::abs(ix - v->downX) > 3 || std::abs(iy - v->downY) > 3))
        v->dragging = true;   // 位移超过阈值 → 视为拖拽选区
    v->dirty.store(true, std::memory_order_release);
}

// ================================================================
//  子类化 WndProc (GUI 线程): 精确的每窗口键盘/鼠标事件
//  同一处理函数安装在两个窗口上:
//    - "HighGUI class" 子窗口  → 鼠标消息 (按光标位置路由)
//    - "Main HighGUI class" 根 → 键盘消息 (发给焦点窗口) + WM_CLOSE
// ================================================================
static LRESULT CALLBACK DbgWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    DbgView* v = (DbgView*)GetPropA(hwnd, DBG_PROP_NAME);
    if (!v) {
        return DefWindowProc(hwnd, msg, wParam, lParam);
    }

    switch (msg) {
        case WM_MOUSEMOVE: {
            DbgTrackMouse(v, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
            break;
        }
        case WM_NCMOUSEMOVE: {
            // 光标滑到标题栏/边框 (非客户区) 时仍跟踪:
            // 屏幕坐标 → 客户区 → 钳制到边缘 → 坐标稳定停在 0,0 / W-1,H-1,
            // 避免"找角落坐标时鼠标滑出窗口"导致十字线丢失。
            if (v->mapImgW > 0) {
                POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
                ScreenToClient(hwnd, &pt);
                RECT rc; GetClientRect(hwnd, &rc);
                long cx = std::max(0L, std::min(rc.right - 1, (long)pt.x));
                long cy = std::max(0L, std::min(rc.bottom - 1, (long)pt.y));
                DbgTrackMouse(v, (int)cx, (int)cy);
            }
            break;
        }
        case WM_LBUTTONDOWN: {
            if (v->mapImgW > 0) {
                int ix, iy;
                DbgClientToImage(v, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), ix, iy);
                v->lDown = true; v->dragging = false;
                v->downX = ix; v->downY = iy;
                v->hasMouseG = true; v->curX = ix; v->curY = iy;
                SetCapture(hwnd);   // 拖拽选区时即使滑出窗口也持续跟踪
                v->dirty.store(true, std::memory_order_release);
            }
            break;
        }
        case WM_LBUTTONUP: {
            if (v->lDown) {
                if (v->dragging) {
                    // ---- 区域选择完成 ----
                    int x0 = std::min(v->downX, v->curX), y0 = std::min(v->downY, v->curY);
                    int w = std::abs(v->curX - v->downX) + 1;
                    int h = std::abs(v->curY - v->downY) + 1;
                    if (w >= 5 && h >= 5) {
                        v->hasRegionG = true;
                        v->rX = x0; v->rY = y0; v->rW = w; v->rH = h;
                        {
                            std::lock_guard<std::mutex> l(v->uiMutex);
                            v->hasRegion = true;
                            v->regX = x0; v->regY = y0; v->regW = w; v->regH = h;
                        }
                        char buf[96];
                        snprintf(buf, sizeof(buf), "(%d, %d, %d, %d)", x0, y0, w, h);
                        DbgCopyToClipboardAsync(buf);
                    }
                } else {
                    // ---- 单击: 复制坐标 ----
                    {
                        std::lock_guard<std::mutex> l(v->uiMutex);
                        v->hasClick = true;
                        v->clickX = v->curX; v->clickY = v->curY;
                    }
                    char buf[64];
                    snprintf(buf, sizeof(buf), "(%d, %d)", v->curX, v->curY);
                    DbgCopyToClipboardAsync(buf);
                }
            }
            v->lDown = false; v->dragging = false;
            ReleaseCapture();
            v->dirty.store(true, std::memory_order_release);
            break;
        }
        case WM_RBUTTONDOWN: {
            // 右键: 取消区域选择
            if (v->hasRegionG) {
                v->hasRegionG = false;
                {
                    std::lock_guard<std::mutex> l(v->uiMutex);
                    v->hasRegion = false;
                }
                v->dirty.store(true, std::memory_order_release);
            }
            break;
        }
        case WM_KEYDOWN: {
            // 第1路: 原始键按下 (不依赖 TranslateMessage / 输入法状态)
            // (键盘消息到达根窗口 —— 焦点持有者)
            if (wParam == VK_ESCAPE || wParam == 'Q') {
                PostMessage(hwnd, WM_CLOSE, 0, 0);
            } else if (wParam == 'S') {
                if (DbgKeyDebounce(v)) DbgSaveSnapshot(v);
            }
            break;
        }
        case WM_CHAR: {
            // 第2路: 字符消息兜底 (个别环境 WM_KEYDOWN 不达而 WM_CHAR 达)
            if (wParam == 's' || wParam == 'S') {
                if (DbgKeyDebounce(v)) DbgSaveSnapshot(v);
            } else if (wParam == 'q' || wParam == 'Q') {
                PostMessage(hwnd, WM_CLOSE, 0, 0);
            }
            break;
        }
        case WM_SIZE: {
            // 拖拽边框期间系统进入模态循环, GUI 主循环被阻塞, OpenCV 会把
            // 缓存位图拉伸铺满新客户区 (画面变形) → 这里同步重建 letterbox 重画
            // (重入保护: 防止重画引发的尺寸变化递归调用)
            if (v->windowCreated.load(std::memory_order_acquire) && !v->inSizeHandler) {
                v->inSizeHandler = true;
                v->dirty.store(true, std::memory_order_release);
                DbgRepaintNow(v, (int)LOWORD(lParam), (int)HIWORD(lParam));
                v->inSizeHandler = false;
            }
            break;
        }
        case WM_CLOSE: {
            // 不直接销毁 (OpenCV 窗口销毁必须在 GUI 线程统一做),
            // 标记请求, 由 GUI 主循环 teardown
            v->running.store(false, std::memory_order_release);
            v->closeRequested.store(true, std::memory_order_release);
            return 0;
        }
    }
    // 转发回各自窗口的原 WndProc (子窗口/根窗口各持有原过程)
    WNDPROC orig = (hwnd == v->rootHwnd) ? v->origRootProc : v->origProc;
    if (orig) return CallWindowProc(orig, hwnd, msg, wParam, lParam);
    return DefWindowProc(hwnd, msg, wParam, lParam);
}

// ================================================================
//  窗口生命周期 (仅 GUI 线程调用)
// ================================================================
static bool DbgEnsureWindow(DbgView* v) {
    try {
        cv::namedWindow(v->winName, cv::WINDOW_NORMAL);
        cv::resizeWindow(v->winName, v->initW, v->initH);
    } catch (...) {
        DbgSetError("DbgView: 创建窗口失败");
        return false;
    }
    v->hwnd = (HWND)cvGetWindowHandle(v->winName.c_str());
    if (!v->hwnd) {
        DbgSetError("DbgView: 获取窗口句柄失败");
        return false;
    }
    // cvGetWindowHandle 返回 "HighGUI class" 客户区【子窗口】;
    // 键盘焦点/标题栏/WM_CLOSE 属于顶层 "Main HighGUI class"【根窗口】。
    // 鼠标路由到子窗口, 键盘路由到根窗口 → 两个都子类化。
    v->rootHwnd = GetAncestor(v->hwnd, GA_ROOT);
    if (v->rootHwnd == v->hwnd) v->rootHwnd = nullptr; // 兜底: 某些环境直接返回顶层

    // 子类化子窗口: 拦截鼠标消息
    SetPropA(v->hwnd, DBG_PROP_NAME, (HANDLE)v);
    v->origProc = (WNDPROC)SetWindowLongPtr(v->hwnd, GWLP_WNDPROC, (LONG_PTR)DbgWndProc);
    if (!v->origProc) {
        DbgSetError("DbgView: 子类化窗口失败");
        RemovePropA(v->hwnd, DBG_PROP_NAME);
        return false;
    }
    // 子类化根窗口: 拦截键盘 (WM_KEYDOWN/WM_CHAR) + WM_CLOSE (X 按钮)
    if (v->rootHwnd) {
        SetPropA(v->rootHwnd, DBG_PROP_NAME, (HANDLE)v);
        v->origRootProc = (WNDPROC)SetWindowLongPtr(v->rootHwnd, GWLP_WNDPROC, (LONG_PTR)DbgWndProc);
        if (!v->origRootProc) {
            // 根窗口子类化失败: 仍保留子窗口 (鼠标可用), 键盘走第3路轮询兜底
            RemovePropA(v->rootHwnd, DBG_PROP_NAME);
            v->rootHwnd = nullptr;
        }
    }
    // 禁用输入法: 窗口获得焦点时不激活中文 IME, 按键直接走 WM_KEYDOWN
    // (旧版曾怀疑此调用导致键盘失效, 后查明真因是子类化了错误窗口,
    //  键盘消息从未到达; 根窗口子类化修复后此调用安全)
    if (v->rootHwnd) ImmAssociateContext(v->rootHwnd, NULL);
    if (v->hwnd) ImmAssociateContext(v->hwnd, NULL);
    return true;
}

static void DbgTeardownWindow(DbgView* v) {
    if (v->hwnd) {
        // 先还原两个窗口的 WndProc, 再销毁 (销毁消息走 OpenCV 原始处理)
        if (v->rootHwnd && v->origRootProc) {
            SetWindowLongPtr(v->rootHwnd, GWLP_WNDPROC, (LONG_PTR)v->origRootProc);
            RemovePropA(v->rootHwnd, DBG_PROP_NAME);
        }
        v->origRootProc = nullptr;
        v->rootHwnd = nullptr;
        if (v->origProc) {
            SetWindowLongPtr(v->hwnd, GWLP_WNDPROC, (LONG_PTR)v->origProc);
            v->origProc = nullptr;
        }
        RemovePropA(v->hwnd, DBG_PROP_NAME);
        try { cv::destroyWindow(v->winName); } catch (...) {}
        v->hwnd = nullptr;
    }
}

// ================================================================
//  绘制 (仅 GUI 线程)
// ================================================================
static void DbgBuildCanvas(DbgView* v, const cv::Mat& local, int cw, int ch, uint64_t seq) {
    double scale = std::min(cw / (double)local.cols, ch / (double)local.rows);
    int dw = std::max(1, (int)(local.cols * scale + 0.5));
    int dh = std::max(1, (int)(local.rows * scale + 0.5));
    int offX = (cw - dw) / 2, offY = (ch - dh) / 2;

    v->canvasBase = cv::Mat(ch, cw, local.type(), cv::Scalar::all(0));
    cv::Mat roi = v->canvasBase(cv::Rect(offX, offY, dw, dh));
    int interp = (dw < local.cols) ? cv::INTER_AREA : cv::INTER_LINEAR;
    try { cv::resize(local, roi, roi.size(), 0, 0, interp); } catch (...) {}

    v->mapScale = scale; v->mapOffX = offX; v->mapOffY = offY;
    v->mapImgW = local.cols; v->mapImgH = local.rows;
    v->lastCW = cw; v->lastCH = ch; v->baseSeq = seq;
    v->firstDraw = false;
}

static void DbgDrawOverlay(DbgView* v, cv::Mat& disp, const cv::Mat& local) {
    const double sc = v->mapScale;
    auto toC = [&](double ix, double iy) {
        return cv::Point((int)(v->mapOffX + ix * sc), (int)(v->mapOffY + iy * sc));
    };

    // 已锁定区域: 绿色实线框
    if (v->hasRegionG) {
        cv::rectangle(disp, toC(v->rX, v->rY), toC(v->rX + v->rW, v->rY + v->rH),
                      cv::Scalar(0, 255, 0, 255), 2, cv::LINE_AA);
    }
    // 拖拽中: 黄色框
    if (v->lDown && v->dragging) {
        int x0 = std::min(v->downX, v->curX), y0 = std::min(v->downY, v->curY);
        int x1 = std::max(v->downX, v->curX), y1 = std::max(v->downY, v->curY);
        cv::rectangle(disp, toC(x0, y0), toC(x1 + 1, y1 + 1),
                      cv::Scalar(0, 255, 255, 255), 1, cv::LINE_AA);
    }
    // 十字线 + 坐标/像素值/区域尺寸
    if (v->hasMouseG) {
        int cx = (int)(v->mapOffX + v->curX * sc);
        int cy = (int)(v->mapOffY + v->curY * sc);
        cv::line(disp, cv::Point(0, cy), cv::Point(disp.cols - 1, cy), cv::Scalar(0, 255, 0, 255), 1, cv::LINE_AA);
        cv::line(disp, cv::Point(cx, 0), cv::Point(cx, disp.rows - 1), cv::Scalar(0, 255, 0, 255), 1, cv::LINE_AA);

        char info[128];
        int ix = std::min(v->curX, local.cols - 1);
        int iy = std::min(v->curY, local.rows - 1);
        if (local.channels() == 4) {
            cv::Vec4b px = local.at<cv::Vec4b>(iy, ix);
            snprintf(info, sizeof(info), "(%d, %d) B:%d G:%d R:%d", ix, iy, px[0], px[1], px[2]);
        } else {
            cv::Vec3b px = local.at<cv::Vec3b>(iy, ix);
            snprintf(info, sizeof(info), "(%d, %d) B:%d G:%d R:%d", ix, iy, px[0], px[1], px[2]);
        }
        if (v->lDown && v->dragging) {
            int w = std::abs(v->curX - v->downX) + 1;
            int h = std::abs(v->curY - v->downY) + 1;
            snprintf(info + strlen(info), sizeof(info) - strlen(info), "  [%dx%d]", w, h);
        }
        int tx = cx + 12, ty = cy - 10;
        if (tx + 310 > disp.cols) tx = std::max(0, cx - 320);
        if (ty - 16 < 0) ty = cy + 24;
        cv::putText(disp, info, cv::Point(tx + 1, ty + 1), cv::FONT_HERSHEY_SIMPLEX, 0.5,
                    cv::Scalar(0, 0, 0, 255), 2, cv::LINE_AA);
        cv::putText(disp, info, cv::Point(tx, ty), cv::FONT_HERSHEY_SIMPLEX, 0.5,
                    cv::Scalar(255, 255, 255, 255), 1, cv::LINE_AA);
    }
}

// 立即取最新帧重建 letterbox 并重画 (仅 GUI 线程: 主循环或 WM_SIZE 调用)
// WM_SIZE 场景: 用户拖边框时主循环被模态循环阻塞, 必须在这里同步重画,
// 否则看到的是 OpenCV 把旧画面拉伸铺满新客户区的变形效果。
static void DbgRepaintNow(DbgView* v, int cw, int ch) {
    if (cw <= 0 || ch <= 0) return;
    cv::Mat local;
    uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> l(v->frameMutex);
        if (!v->frame.empty()) { local = v->frame; seq = v->frameSeq; }
    }
    if (local.empty()) return;

    DbgBuildCanvas(v, local, cw, ch, seq);
    cv::Mat disp = v->canvasBase;
    if (v->hasMouseG || v->lDown || v->hasRegionG) {
        disp = v->canvasBase.clone();
        DbgDrawOverlay(v, disp, local);
    }
    try { cv::imshow(v->winName, disp); } catch (...) {}
}

// ================================================================
//  全局 GUI 主循环: 所有窗口一个线程、一个消息泵
// ================================================================
static void DbgGuiLoop() {
    while (g_guiRunning.load(std::memory_order_acquire)) {
        std::vector<DbgView*> views;
        {
            std::lock_guard<std::mutex> l(g_guiMutex);
            views = g_views;
        }

        bool anyWindow = false;
        for (DbgView* v : views) {
            if (v->windowDestroyed.load(std::memory_order_acquire)) continue;

            // 关闭请求 → 统一销毁
            if (v->closeRequested.load(std::memory_order_acquire)) {
                DbgTeardownWindow(v);
                v->windowDestroyed.store(true, std::memory_order_release);
                v->running.store(false, std::memory_order_release);
                continue;
            }
            // 首次: 创建窗口
            if (!v->windowCreated.load(std::memory_order_acquire)) {
                if (DbgEnsureWindow(v)) {
                    v->windowCreated.store(true, std::memory_order_release);
                    v->running.store(true, std::memory_order_release);
                    v->dirty.store(true, std::memory_order_release);
                } else {
                    v->windowDestroyed.store(true, std::memory_order_release);
                }
                continue;
            }
            anyWindow = true;

            // 第3路兜底: 直接轮询异步键状态 (消息路由异常/输入法干扰时仍能响应)
            // 仅当本窗口处于前台时生效, 不会误吃其他程序的按键
            // (前台窗口是根窗口 "Main HighGUI class", 不是客户区子窗口!)
            HWND fg = GetForegroundWindow();
            bool isForeground = (fg == v->rootHwnd) || (fg == v->hwnd) ||
                                (v->rootHwnd && GetAncestor(fg, GA_ROOT) == v->rootHwnd);
            if (isForeground) {
                if (GetAsyncKeyState('S') & 1) {
                    if (DbgKeyDebounce(v)) DbgSaveSnapshot(v);
                }
                if ((GetAsyncKeyState('Q') & 1) || (GetAsyncKeyState(VK_ESCAPE) & 1)) {
                    v->closeRequested.store(true, std::memory_order_release);
                }
            }

            // 取最新帧 (浅拷贝, 槽内 Mat 替换时引用计数保安全)
            cv::Mat local;
            uint64_t seq = 0;
            {
                std::lock_guard<std::mutex> l(v->frameMutex);
                if (!v->frame.empty()) { local = v->frame; seq = v->frameSeq; }
            }
            if (local.empty()) continue;

            RECT rc;
            if (!GetClientRect(v->hwnd, &rc)) continue;
            int cw = rc.right, ch = rc.bottom;
            if (cw <= 0 || ch <= 0) continue;

            bool rebuild = v->firstDraw || seq != v->baseSeq || cw != v->lastCW || ch != v->lastCH;
            if (rebuild) DbgBuildCanvas(v, local, cw, ch, seq);

            if (rebuild || v->dirty.exchange(false, std::memory_order_acq_rel)) {
                cv::Mat disp = v->canvasBase;
                if (v->hasMouseG || v->lDown || v->hasRegionG) {
                    disp = v->canvasBase.clone();
                    DbgDrawOverlay(v, disp, local);
                }
                try { cv::imshow(v->winName, disp); } catch (...) {}
            }
        }

        // 唯一的消息泵: 服务本线程所有窗口 (也驱动 WndProc 事件分发)
        if (anyWindow) {
            try { cv::waitKey(10); } catch (...) {}
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
}

// ================================================================
//  内部实现 (导出 API 与内部桥接共用)
// ================================================================
static DbgView* DbgViewOpenImpl(const char* title, int width, int height) {
    if (!title || !title[0]) {
        DbgSetError("title 为空");
        return nullptr;
    }
    DbgView* v = new DbgView();
    v->winName = DbgUtf8ToNative(title);
    v->initW = (width > 0) ? width : 640;
    v->initH = (height > 0) ? height : 480;

    {
        std::lock_guard<std::mutex> l(g_guiMutex);
        g_views.push_back(v);
        // 懒启动全局 GUI 线程
        if (!g_guiRunning.load(std::memory_order_acquire)) {
            g_guiRunning.store(true, std::memory_order_release);
            try {
                g_guiThread = std::thread(DbgGuiLoop);
            } catch (...) {
                g_guiRunning.store(false, std::memory_order_release);
                g_views.pop_back();
                delete v;
                DbgSetError("无法创建 GUI 线程");
                return nullptr;
            }
        }
    }
    return v;
}

static int DbgViewCloseImpl(DbgView* view) {
    if (!view) return DBG_OK;
    view->closeRequested.store(true, std::memory_order_release);
    // 等 GUI 线程销毁窗口 (每轮 ≤10ms + 销毁耗时, 通常 <50ms)
    for (int i = 0; i < 200 && !view->windowDestroyed.load(std::memory_order_acquire); i++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    bool destroyed = view->windowDestroyed.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> l(g_guiMutex);
        g_views.erase(std::remove(g_views.begin(), g_views.end(), view), g_views.end());
    }
    // v2.0.0: 仅当 GUI 线程已确认销毁 (windowDestroyed) 才 delete。
    // 旧版超时后直接 delete — 但 GUI 线程本轮循环可能仍持有旧 views 拷贝中的
    // 该指针, 恢复运行后访问已释放内存 → use-after-free 崩溃。
    // 超时路径改为泄漏该 view (几百字节, 仅在 GUI 线程卡死 >1s 时发生,
    // 调试查看器场景可接受), 绝不冒险。
    if (destroyed) {
        delete view;
    }
    return DBG_OK;
}

// ================================================================
//  ① 打开 / 关闭
// ================================================================
extern "C" DBG_API DbgView* DbgViewOpen(const char* title, int width, int height) {
    return DbgViewOpenImpl(title, width, height);
}

extern "C" DBG_API int DbgViewClose(DbgView* view) {
    return DbgViewCloseImpl(view);
}

extern "C" DBG_API int DbgViewIsRunning(DbgView* view) {
    if (!view) return 0;
    return (view->windowCreated.load(std::memory_order_acquire)
            && !view->windowDestroyed.load(std::memory_order_acquire)
            && view->running.load(std::memory_order_acquire)) ? 1 : 0;
}

// ================================================================
//  ② 喂帧
// ================================================================
extern "C" DBG_API int DbgViewShowBGRA(DbgView* view, const uint8_t* bgra, int width, int height) {
    if (!view) return DBG_ERR_INVALID_PARAM;
    if (!bgra || width <= 0 || height <= 0) return DBG_ERR_INVALID_PARAM;
    if (view->windowDestroyed.load(std::memory_order_acquire)) return DBG_ERR_NOT_RUNNING;

    {
        std::lock_guard<std::mutex> l(view->frameMutex);
        view->frame.create(height, width, CV_8UC4);   // 同尺寸复用缓冲
        memcpy(view->frame.data, bgra, (size_t)width * height * 4);
        view->frameSeq++;
    }
    view->dirty.store(true, std::memory_order_release);
    return DBG_OK;
}

extern "C" DBG_API int DbgViewShowPNG(DbgView* view, const uint8_t* png, int size) {
    if (!view) return DBG_ERR_INVALID_PARAM;
    if (!png || size <= 0) return DBG_ERR_INVALID_PARAM;
    if (view->windowDestroyed.load(std::memory_order_acquire)) return DBG_ERR_NOT_RUNNING;

    cv::Mat img;
    try {
        cv::Mat buf(1, size, CV_8UC1, (void*)png);
        img = cv::imdecode(buf, cv::IMREAD_COLOR);   // → BGR 3ch
    } catch (const cv::Exception& e) {
        DbgSetError(std::string("PNG 解码失败: ") + e.what());
        return DBG_ERR_DECODE_FAILED;
    }
    if (img.empty()) {
        DbgSetError("PNG 解码失败: 无效数据");
        return DBG_ERR_DECODE_FAILED;
    }

    {
        std::lock_guard<std::mutex> l(view->frameMutex);
        view->frame = img;
        view->frameSeq++;
    }
    view->dirty.store(true, std::memory_order_release);
    return DBG_OK;
}

// ================================================================
//  ③ 交互查询
// ================================================================
extern "C" DBG_API int DbgViewGetLastClick(DbgView* view, int* outX, int* outY) {
    if (!view) return 0;
    std::lock_guard<std::mutex> l(view->uiMutex);
    if (!view->hasClick) return 0;
    if (outX) *outX = view->clickX;
    if (outY) *outY = view->clickY;
    return 1;
}

extern "C" DBG_API int DbgViewGetLastRegion(DbgView* view, int* outX, int* outY, int* outW, int* outH) {
    if (!view) return 0;
    std::lock_guard<std::mutex> l(view->uiMutex);
    if (!view->hasRegion) return 0;
    if (outX) *outX = view->regX;
    if (outY) *outY = view->regY;
    if (outW) *outW = view->regW;
    if (outH) *outH = view->regH;
    return 1;
}

// 内部: 编码 PNG (regionOnly=false 无区域时退回全图)
static int DbgEncodePNG(DbgView* view, bool regionOnly, uint8_t* outPng, int* inoutPngSize) {
    int bufSize = *inoutPngSize;
    *inoutPngSize = 0;

    cv::Mat local;
    {
        std::lock_guard<std::mutex> l(view->frameMutex);
        local = view->frame;   // 浅拷贝, 编码期间槽 Mat 不会被释放
    }
    if (local.empty()) {
        DbgSetError("当前无画面");
        return DBG_ERR_NOT_RUNNING;
    }

    if (regionOnly) {
        // 读区域 (锁外拷贝数值, 避免嵌套锁)
        bool has; int rx, ry, rw, rh;
        {
            std::lock_guard<std::mutex> l(view->uiMutex);
            has = view->hasRegion;
            rx = view->regX; ry = view->regY; rw = view->regW; rh = view->regH;
        }
        if (has) {
            rx = std::max(0, std::min(rx, local.cols - 1));
            ry = std::max(0, std::min(ry, local.rows - 1));
            rw = std::max(1, std::min(rw, local.cols - rx));
            rh = std::max(1, std::min(rh, local.rows - ry));
            local = local(cv::Rect(rx, ry, rw, rh));
        }
    }

    std::vector<uchar> png;
    std::vector<int> params = { cv::IMWRITE_PNG_COMPRESSION, 3 };
    if (!cv::imencode(".png", local, png, params)) {
        DbgSetError("PNG 编码失败");
        return DBG_ERR_ENCODE_FAILED;
    }

    size_t need = png.size();
    *inoutPngSize = (int)need;
    if (!outPng || (size_t)bufSize < need) {
        DbgSetError("PNG 缓冲区不足: 需要 " + std::to_string(need) + " 字节");
        return DBG_ERR_BUFFER_TOO_SMALL;
    }
    memcpy(outPng, png.data(), need);
    return DBG_OK;
}

extern "C" DBG_API int DbgViewSnapshotPNG(DbgView* view, uint8_t* outPng, int* inoutPngSize) {
    if (!view || !inoutPngSize) return DBG_ERR_INVALID_PARAM;
    return DbgEncodePNG(view, false, outPng, inoutPngSize);
}

extern "C" DBG_API int DbgViewSnapshotRegionPNG(DbgView* view, uint8_t* outPng, int* inoutPngSize) {
    if (!view || !inoutPngSize) return DBG_ERR_INVALID_PARAM;
    return DbgEncodePNG(view, true, outPng, inoutPngSize);
}

extern "C" DBG_API const char* DbgViewGetLastSavePath(DbgView* view) {
    if (!view) return "";
    static thread_local std::string result;
    {
        std::lock_guard<std::mutex> l(view->uiMutex);
        // 内部存的是本地 ANSI 路径, 回传前转 UTF-8 (Go 侧直接打印不乱码)
        result = DbgNativeToUtf8(view->lastSavePath.c_str());
    }
    return result.c_str();
}

// ================================================================
//  ④ 错误查询
// ================================================================
extern "C" DBG_API const char* DbgViewGetLastError(void) {
    return g_dbgError.c_str();
}


// ================================================================
//  DLL 内部桥接 (不导出, 供 capture_ops 等模块复用全局 GUI 线程)
//  声明见 dbg_view_internal.h
// ================================================================
DbgView* DbgViewOpenInternal(const char* utf8Title, int width, int height) {
    return DbgViewOpenImpl(utf8Title, width, height);
}

void DbgViewCloseInternal(DbgView* view) {
    DbgViewCloseImpl(view);
}

bool DbgViewIsOpenInternal(DbgView* view) {
    return DbgViewIsRunning(view) != 0;
}

void DbgViewSetFrameMat(DbgView* view, const cv::Mat& frame) {
    if (!view || frame.empty()) return;
    if (view->windowDestroyed.load(std::memory_order_acquire)) return;
    {
        std::lock_guard<std::mutex> l(view->frameMutex);
        view->frame = frame.clone();   // BGR/BGRA 均可, imshow 通吃
        view->frameSeq++;
    }
    view->dirty.store(true, std::memory_order_release);
}
