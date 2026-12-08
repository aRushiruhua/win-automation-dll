// ================================================================
//  wgc_capture.cpp — Windows Graphics Capture 截图模块实现
//  编译要求: Windows 10 1903+ (SDK 10.0.18362+), C++17
//  依赖: d3d11.lib, dxgi.lib, OpenCV
// ================================================================

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

// 定义为导出模式
#define WGC_CAPTURE_EXPORTS
#include "wgc_capture.h"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <inspectable.h>

// WGC 互操作头 (C 风格 COM)
#include <windows.graphics.capture.interop.h>

// D3D11 ↔ WinRT 互操作头 (提供 IDirect3DDxgiInterfaceAccess / CreateDirect3D11DeviceFromDXGIDevice)
#include <windows.graphics.directx.direct3d11.interop.h>

// C++/WinRT
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.System.h>

#include <opencv2/opencv.hpp>
#include <vector>
#include <mutex>
#include <unordered_map>
#include <memory>
#include <atomic>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

using namespace Microsoft::WRL;
namespace wgc  = winrt::Windows::Graphics::Capture;
namespace wfd  = winrt::Windows::Foundation;
namespace wgdx = winrt::Windows::Graphics::DirectX;
namespace wgdxd3d11 = winrt::Windows::Graphics::DirectX::Direct3D11;

// ================================================================
//  全局状态
// ================================================================
// v2.0.0 线程安全改造 (Go 侧多桥并发截图):
//   - g_wgcInitialized 改 atomic, 消除与 Shutdown 的数据竞争
//   - 新增 g_d3dCtxMutex: D3D11 immediate context (g_d3dContext) 是单线程对象,
//     CopyResource/Map/Unmap/Flush 必须全进程串行; WgcShutdown 的 Flush/Reset
//     走同一把锁, 保证截图线程持锁期间 context 永远有效
//   - 每个 CaptureSessionState 增加 frameMu: 同一窗口/显示器的并发截图互斥
//     (帧池排空 + 事件等待 + lastWidth 写); 不同窗口仍可并发
//   - g_winrtDevice 的读写全部收进 g_sessionMutex, 与 Shutdown 清理互斥
static std::mutex g_wgcMutex;                 // 仅串行化 Init/Shutdown
static std::atomic<bool> g_wgcInitialized{ false };

static ComPtr<ID3D11Device>        g_d3dDevice;   // device 本身线程安全
static ComPtr<ID3D11DeviceContext> g_d3dContext;  // immediate context: 必须串行
static winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice g_winrtDevice{ nullptr };
static std::mutex g_d3dCtxMutex;               // g_d3dContext 使用/销毁 互斥

// ================================================================
//  每个 CaptureSession 的状态
// ================================================================
struct CaptureSessionState {
    wgc::GraphicsCaptureItem           item{ nullptr };
    wgc::Direct3D11CaptureFramePool    framePool{ nullptr };
    wgc::GraphicsCaptureSession        session{ nullptr };
    HANDLE                             frameEvent = nullptr;
    std::atomic<bool>                  frameArrived{ false };
    int                                lastWidth = 0;
    int                                lastHeight = 0;
    std::mutex                         frameMu;   // v2.0.0: 本会话截图串行化

    ~CaptureSessionState() {
        if (session) {
            try { session.Close(); } catch (...) {}
            session = nullptr;
        }
        if (framePool) {
            try { framePool.Close(); } catch (...) {}
            framePool = nullptr;
        }
        item = nullptr;
        if (frameEvent) {
            CloseHandle(frameEvent);
            frameEvent = nullptr;
        }
    }
};

// Session 缓存: HWND/HMONITOR -> CaptureSessionState
static std::mutex g_sessionMutex;
static std::unordered_map<HWND, std::shared_ptr<CaptureSessionState>> g_windowSessions;
static std::unordered_map<HMONITOR, std::shared_ptr<CaptureSessionState>> g_monitorSessions;

// ================================================================
//  错误信息存储 (v2.0.0: thread_local, 并发调用互不覆盖)
// ================================================================
static thread_local std::string g_wgcLastError;

static void SetWgcError(const std::string& msg) {
    g_wgcLastError = msg;
}

static int WgcError(int code, const std::string& msg) {
    SetWgcError(msg);
    return code;
}

// ================================================================
//  内部: 从 ID3D11Texture2D 拷贝到 BGRA 缓冲区
//  v2.0.0: immediate context 使用全程持 g_d3dCtxMutex (D3D11 硬性要求:
//  ID3D11DeviceContext 非线程安全, 并发 CopyResource/Map = 未定义行为/崩溃)。
//  WgcShutdown 的 Flush/Reset 走同一把锁 → 持锁期间 context 保证有效。
// ================================================================
static int CopyTextureToBuffer(
    ID3D11Texture2D* texture,
    uint8_t* outBuffer,
    int bufferSize,
    int* outWidth,
    int* outHeight
) {
    D3D11_TEXTURE2D_DESC desc;
    texture->GetDesc(&desc);

    std::lock_guard<std::mutex> ctxLock(g_d3dCtxMutex);
    if (!g_d3dDevice || !g_d3dContext) {
        return WgcError(WGC_ERR_NOT_INITIALIZED, "WGC not initialized (shutdown race)");
    }

    D3D11_TEXTURE2D_DESC stagingDesc = {};
    stagingDesc.Width = desc.Width;
    stagingDesc.Height = desc.Height;
    stagingDesc.MipLevels = 1;
    stagingDesc.ArraySize = 1;
    stagingDesc.Format = desc.Format;
    stagingDesc.SampleDesc = desc.SampleDesc;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    ComPtr<ID3D11Texture2D> stagingTexture;
    HRESULT hr = g_d3dDevice->CreateTexture2D(&stagingDesc, nullptr,
        stagingTexture.GetAddressOf());
    if (FAILED(hr)) {
        return WgcError(WGC_ERR_CAPTURE_FAILED, "Failed to create staging texture");
    }

    g_d3dContext->CopyResource(stagingTexture.Get(), texture);

    D3D11_MAPPED_SUBRESOURCE mapped;
    hr = g_d3dContext->Map(stagingTexture.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) {
        return WgcError(WGC_ERR_CAPTURE_FAILED, "Failed to map staging texture");
    }

    int actualW = (int)desc.Width;
    int actualH = (int)desc.Height;
    *outWidth = actualW;
    *outHeight = actualH;

    int requiredBytes = actualW * actualH * 4;
    if (bufferSize < requiredBytes) {
        g_d3dContext->Unmap(stagingTexture.Get(), 0);
        return WGC_ERR_BUFFER_TOO_SMALL;
    }

    uint8_t* src = static_cast<uint8_t*>(mapped.pData);
    if (mapped.RowPitch == (UINT)(actualW * 4)) {
        memcpy(outBuffer, src, requiredBytes);
    } else {
        for (int y = 0; y < actualH; y++) {
            memcpy(
                outBuffer + (size_t)y * actualW * 4,
                src + (size_t)y * mapped.RowPitch,
                (size_t)actualW * 4
            );
        }
    }

    g_d3dContext->Unmap(stagingTexture.Get(), 0);
    return WGC_OK;
}

// ================================================================
//  内部: 从 WinRT surface 获取 ID3D11Texture2D
//  使用 IDirect3DDxgiInterfaceAccess (windows.graphics.directx.direct3d11.interop.h)
// ================================================================
static ComPtr<ID3D11Texture2D> GetD3D11TextureFromSurface(
    const winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DSurface& surface
) {
    if (!surface) return nullptr;

    // 通过 IInspectable -> QI -> IDirect3DDxgiInterfaceAccess -> GetInterface
    winrt::com_ptr<IInspectable> inspectable;
    try {
        inspectable = surface.as<IInspectable>();
    } catch (...) {
        return nullptr;
    }

    ComPtr<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess> dxgiAccess;
    HRESULT hr = inspectable->QueryInterface(IID_PPV_ARGS(dxgiAccess.GetAddressOf()));
    if (FAILED(hr)) return nullptr;

    ComPtr<ID3D11Texture2D> texture;
    hr = dxgiAccess->GetInterface(IID_PPV_ARGS(texture.GetAddressOf()));
    if (FAILED(hr)) return nullptr;

    return texture;
}

// ================================================================
//  ① WgcInit / WgcShutdown
// ================================================================

int WgcInit(void) {
    // 注意: 初始化(创建D3D设备)不加解锁门禁 — 门禁在捕获接口上(WgcCaptureWindow等)。
    // 若在此加 APG_CHECK_FEAT, Go端在解锁前调用 WgcInit 会被拒绝(-99),
    // g_wgcInitialized 保持 false, 解锁后截图全部报 "WGC not initialized"(时序耦合bug)。
    std::lock_guard<std::mutex> lock(g_wgcMutex);

    if (g_wgcInitialized.load(std::memory_order_acquire)) return WGC_OK;

    if (!WgcIsSupported()) {
        return WgcError(WGC_ERR_NOT_INITIALIZED,
            "WGC not supported: requires Windows 10 version 1903+");
    }

    UINT createFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
#ifdef _DEBUG
    createFlags |= D3D11_CREATE_DEVICE_DEBUG;
#endif

    D3D_FEATURE_LEVEL featureLevels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };

    HRESULT hr = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        createFlags,
        featureLevels,
        ARRAYSIZE(featureLevels),
        D3D11_SDK_VERSION,
        g_d3dDevice.GetAddressOf(),
        nullptr,
        g_d3dContext.GetAddressOf()
    );

    if (FAILED(hr)) {
        hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_WARP,
            nullptr,
            createFlags,
            featureLevels,
            ARRAYSIZE(featureLevels),
            D3D11_SDK_VERSION,
            g_d3dDevice.GetAddressOf(),
            nullptr,
            g_d3dContext.GetAddressOf()
        );
    }

    if (FAILED(hr)) {
        g_d3dDevice.Reset();
        g_d3dContext.Reset();
        return WgcError(WGC_ERR_NO_DEVICE, "Failed to create D3D11 device");
    }

    // 创建 WinRT IDirect3DDevice 包装
    // 使用 CreateDirect3D11DeviceFromDXGIDevice (interop.h 全局函数)
    try {
        ComPtr<IDXGIDevice> dxgiDevice;
        hr = g_d3dDevice.As(&dxgiDevice);
        if (FAILED(hr)) {
            g_d3dDevice.Reset();
            g_d3dContext.Reset();
            return WgcError(WGC_ERR_NO_DEVICE, "Failed to get IDXGIDevice");
        }

        winrt::com_ptr<IInspectable> inspectableDevice;
        hr = CreateDirect3D11DeviceFromDXGIDevice(
            dxgiDevice.Get(),
            inspectableDevice.put()
        );
        if (FAILED(hr)) {
            g_d3dDevice.Reset();
            g_d3dContext.Reset();
            return WgcError(WGC_ERR_NO_DEVICE,
                "CreateDirect3D11DeviceFromDXGIDevice failed");
        }

        g_winrtDevice = inspectableDevice.as<wgdxd3d11::IDirect3DDevice>();

    } catch (...) {
        g_d3dDevice.Reset();
        g_d3dContext.Reset();
        g_winrtDevice = nullptr;
        return WgcError(WGC_ERR_NO_DEVICE,
            "Failed to create WinRT Direct3DDevice wrapper");
    }

    g_wgcInitialized.store(true, std::memory_order_release);
    return WGC_OK;
}

void WgcShutdown(void) {
    // v2.0.0 锁序 (与截图路径 frameMu → d3dCtxMutex 保持一致, 无死锁环):
    //   g_wgcMutex (防与 Init 并发)
    //     → g_sessionMutex (清空 sessions + 置空 winrtDevice, 与 GetOrCreate 互斥)
    //     → g_d3dCtxMutex (Flush/Reset device+context, 与 CopyTextureToBuffer 互斥)
    std::lock_guard<std::mutex> lock(g_wgcMutex);

    {
        std::lock_guard<std::mutex> slock(g_sessionMutex);
        g_windowSessions.clear();
        g_monitorSessions.clear();
        g_winrtDevice = nullptr;
    }

    {
        std::lock_guard<std::mutex> ctxLock(g_d3dCtxMutex);
        if (g_d3dContext) {
            g_d3dContext->Flush();
            g_d3dContext.Reset();
        }
        g_d3dDevice.Reset();
    }
    g_wgcInitialized.store(false, std::memory_order_release);
}

// ================================================================
//  内部: 创建 GraphicsCaptureItem
// ================================================================

static wgc::GraphicsCaptureItem CreateCaptureItemForWindow(HWND hwnd) {
    auto interopFactory = winrt::get_activation_factory<
        wgc::GraphicsCaptureItem,
        IGraphicsCaptureItemInterop
    >();

    wgc::GraphicsCaptureItem item{ nullptr };
    HRESULT hr = interopFactory->CreateForWindow(
        hwnd,
        winrt::guid_of<wgc::GraphicsCaptureItem>(),
        winrt::put_abi(item)
    );

    if (FAILED(hr)) {
        SetWgcError("Failed to create capture item for window");
        return nullptr;
    }
    return item;
}

static wgc::GraphicsCaptureItem CreateCaptureItemForMonitor(HMONITOR hMonitor) {
    auto interopFactory = winrt::get_activation_factory<
        wgc::GraphicsCaptureItem,
        IGraphicsCaptureItemInterop
    >();

    wgc::GraphicsCaptureItem item{ nullptr };
    HRESULT hr = interopFactory->CreateForMonitor(
        hMonitor,
        winrt::guid_of<wgc::GraphicsCaptureItem>(),
        winrt::put_abi(item)
    );

    if (FAILED(hr)) {
        SetWgcError("Failed to create capture item for monitor");
        return nullptr;
    }
    return item;
}

// ================================================================
//  内部: 获取或创建 CaptureSession
// ================================================================

static std::shared_ptr<CaptureSessionState>
GetOrCreateWindowSession(HWND hwnd) {
    std::lock_guard<std::mutex> lock(g_sessionMutex);

    auto it = g_windowSessions.find(hwnd);
    if (it != g_windowSessions.end()) {
        if (IsWindow(hwnd)) {
            return it->second;
        } else {
            g_windowSessions.erase(it);
        }
    }

    // v2.0.0: 锁内复查 — 入口的检查后可能恰好发生 WgcShutdown (device 已释放)
    if (!g_wgcInitialized.load(std::memory_order_acquire)) {
        SetWgcError("WGC not initialized (shutdown race)");
        return nullptr;
    }
    // 局部拷贝 winrt device (AddRef), Shutdown 置空全局不影响本会话创建
    auto winrtDevice = g_winrtDevice;
    if (!winrtDevice) {
        SetWgcError("WGC device not available");
        return nullptr;
    }

    auto state = std::make_shared<CaptureSessionState>();
    state->frameEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!state->frameEvent) {
        SetWgcError("Failed to create frame event");
        return nullptr;
    }

    try {
        state->item = CreateCaptureItemForWindow(hwnd);
        if (!state->item) return nullptr;

        auto size = state->item.Size();
        state->lastWidth = size.Width;
        state->lastHeight = size.Height;

        // DirectXPixelFormat 在 winrt::Windows::Graphics::DirectX 命名空间
        // 使用 CreateFreeThreaded: FrameArrived 回调在线程池线程触发，
        // 不依赖创建线程的 DispatcherQueue (DLL 场景下通常没有)
        state->framePool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
            winrtDevice,
            wgdx::DirectXPixelFormat::B8G8R8A8UIntNormalized,
            2,
            size
        );

        state->framePool.FrameArrived(
            [state](auto&, auto&) {
                state->frameArrived.store(true);
                SetEvent(state->frameEvent);
            }
        );

        state->session = state->framePool.CreateCaptureSession(state->item);
        state->session.StartCapture();

        g_windowSessions[hwnd] = state;
        return state;

    } catch (const winrt::hresult_error& e) {
        SetWgcError("Failed to create window capture session: " +
            winrt::to_string(e.message()));
        return nullptr;
    } catch (...) {
        SetWgcError("Failed to create window capture session");
        return nullptr;
    }
}

static std::shared_ptr<CaptureSessionState>
GetOrCreateMonitorSession(HMONITOR hMonitor) {
    std::lock_guard<std::mutex> lock(g_sessionMutex);

    auto it = g_monitorSessions.find(hMonitor);
    if (it != g_monitorSessions.end()) {
        return it->second;
    }

    // v2.0.0: 同 GetOrCreateWindowSession — 锁内复查 + 局部 device 引用
    if (!g_wgcInitialized.load(std::memory_order_acquire)) {
        SetWgcError("WGC not initialized (shutdown race)");
        return nullptr;
    }
    auto winrtDevice = g_winrtDevice;
    if (!winrtDevice) {
        SetWgcError("WGC device not available");
        return nullptr;
    }

    auto state = std::make_shared<CaptureSessionState>();
    state->frameEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!state->frameEvent) {
        SetWgcError("Failed to create frame event");
        return nullptr;
    }

    try {
        state->item = CreateCaptureItemForMonitor(hMonitor);
        if (!state->item) return nullptr;

        auto size = state->item.Size();
        state->lastWidth = size.Width;
        state->lastHeight = size.Height;

        state->framePool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
            winrtDevice,
            wgdx::DirectXPixelFormat::B8G8R8A8UIntNormalized,
            2,
            size
        );

        state->framePool.FrameArrived(
            [state](auto&, auto&) {
                state->frameArrived.store(true);
                SetEvent(state->frameEvent);
            }
        );

        state->session = state->framePool.CreateCaptureSession(state->item);
        state->session.StartCapture();

        g_monitorSessions[hMonitor] = state;
        return state;

    } catch (const winrt::hresult_error& e) {
        SetWgcError("Failed to create monitor capture session: " +
            winrt::to_string(e.message()));
        return nullptr;
    } catch (...) {
        SetWgcError("Failed to create monitor capture session");
        return nullptr;
    }
}

// ================================================================
//  内部: 获取帧并拷贝到 CPU 缓冲区
// ================================================================

static int AcquireFrameAndCopy(
    std::shared_ptr<CaptureSessionState> state,
    uint8_t* outBuffer,
    int bufferSize,
    int* outWidth,
    int* outHeight,
    int timeoutMs
) {
    if (!state) {
        return WgcError(WGC_ERR_CAPTURE_FAILED, "No capture session");
    }

    // v2.0.0: 同一窗口/显示器的并发截图串行化 —
    // 帧池排空 + 事件复位/等待 + lastWidth 写入对同一 session 必须互斥,
    // 否则两个线程交错排空会互相抢帧/丢事件信号。不同窗口的截图仍并发。
    std::lock_guard<std::mutex> sessLock(state->frameMu);

    try {
        auto size = state->item.Size();
        state->lastWidth = size.Width;
        state->lastHeight = size.Height;
    } catch (...) {}

    *outWidth = state->lastWidth;
    *outHeight = state->lastHeight;

    if (state->lastWidth <= 0 || state->lastHeight <= 0) {
        return WgcError(WGC_ERR_CAPTURE_FAILED, "Invalid capture size");
    }

    int requiredSize = state->lastWidth * state->lastHeight * 4;
    if (bufferSize < requiredSize) {
        return WGC_ERR_BUFFER_TOO_SMALL;
    }

    try {
        // ---- 关键修复: 先排空帧池中积压的旧帧 ----
        // WGC 帧池是 FIFO 队列: TryGetNextFrame 返回最旧的一帧，
        // 且池满(2 个缓冲区)后新帧会被直接丢弃。
        // 如果每次调用只取 1 帧、消费速度低于生产速度(视频窗口 30~60fps)，
        // 会一直读到几个轮询周期前的旧画面(表现为截图延迟数秒)。
        // 这里先丢弃所有积压帧，再等新帧，保证拿到的是最新画面。
        {
            wgc::Direct3D11CaptureFrame stale{ nullptr };
            while ((stale = state->framePool.TryGetNextFrame())) {
                try { stale.Close(); } catch (...) {}
                stale = nullptr;
            }
        }

        // 排空之后再复位事件，等待新帧到达
        // (顺序不能反: 先 Reset 再排空会丢掉排空期间到达的帧信号)
        ResetEvent(state->frameEvent);
        state->frameArrived.store(false);

        DWORD waitTimeout = (timeoutMs > 0) ? (DWORD)timeoutMs : 100;
        DWORD waitResult = WaitForSingleObject(state->frameEvent, waitTimeout);
        if (waitResult == WAIT_FAILED) {
            return WgcError(WGC_ERR_TIMEOUT, "Frame wait failed");
        }
        // timeoutMs=0 且超时也算正常 — 拿当前帧

        // 获取帧: 排空帧池，只保留最后一帧(最新)
        wgc::Direct3D11CaptureFrame frame{ nullptr };
        {
            wgc::Direct3D11CaptureFrame next{ nullptr };
            while ((next = state->framePool.TryGetNextFrame())) {
                if (frame) {
                    try { frame.Close(); } catch (...) {}
                }
                frame = next;
                next = nullptr;
            }
        }

        // 等待期间没有新帧时，短暂重试
        if (!frame) {
            int maxAttempts = 5;
            while (maxAttempts-- > 0) {
                frame = state->framePool.TryGetNextFrame();
                if (frame) break;
                Sleep(1);
            }
        }

        if (!frame) {
            return WgcError(WGC_ERR_TIMEOUT, "No frame available");
        }

        auto surface = frame.Surface();
        auto tex = GetD3D11TextureFromSurface(surface);
        if (!tex) {
            return WgcError(WGC_ERR_CAPTURE_FAILED, "Failed to get D3D11 texture");
        }

        return CopyTextureToBuffer(tex.Get(), outBuffer, bufferSize,
            outWidth, outHeight);

    } catch (const winrt::hresult_error& e) {
        return WgcError(WGC_ERR_CAPTURE_FAILED,
            "Frame acquisition error: " + winrt::to_string(e.message()));
    } catch (...) {
        return WgcError(WGC_ERR_CAPTURE_FAILED, "Frame acquisition error");
    }
}

// ================================================================
//  ② WgcCaptureWindow
// ================================================================

int WgcCaptureWindow(
    void* hwnd,
    uint8_t* outBuffer,
    int bufferSize,
    int* outWidth,
    int* outHeight,
    int timeoutMs
) {

    if (!g_wgcInitialized.load(std::memory_order_acquire)) {
        // 惰性初始化兜底: Go端漏调/早调 WgcInit 时自动补初始化
        if (WgcInit() != WGC_OK) {
            return WgcError(WGC_ERR_NOT_INITIALIZED, "WGC not initialized (lazy init failed)");
        }
    }
    if (!hwnd || !outBuffer || !outWidth || !outHeight) {
        return WgcError(WGC_ERR_NO_WINDOW, "Invalid parameters");
    }
    if (!IsWindow((HWND)hwnd)) {
        return WgcError(WGC_ERR_NO_WINDOW, "Invalid window handle");
    }

    auto state = GetOrCreateWindowSession((HWND)hwnd);
    if (!state) return WGC_ERR_CAPTURE_FAILED;

    return AcquireFrameAndCopy(state, outBuffer, bufferSize,
        outWidth, outHeight, timeoutMs);
}

// ================================================================
//  ③ WgcCaptureMonitor
// ================================================================

int WgcCaptureMonitor(
    void* hMonitor,
    uint8_t* outBuffer,
    int bufferSize,
    int* outWidth,
    int* outHeight,
    int timeoutMs
) {
    if (!g_wgcInitialized.load(std::memory_order_acquire)) {
        // 惰性初始化兜底: Go端漏调/早调 WgcInit 时自动补初始化
        if (WgcInit() != WGC_OK) {
            return WgcError(WGC_ERR_NOT_INITIALIZED, "WGC not initialized (lazy init failed)");
        }
    }
    if (!outBuffer || !outWidth || !outHeight) {
        return WgcError(WGC_ERR_NO_MONITOR, "Invalid parameters");
    }

    HMONITOR mon = (HMONITOR)hMonitor;
    if (!mon) {
        POINT pt = { 0, 0 };
        mon = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
        if (!mon) {
            return WgcError(WGC_ERR_NO_MONITOR, "Failed to get primary monitor");
        }
    }

    auto state = GetOrCreateMonitorSession(mon);
    if (!state) return WGC_ERR_CAPTURE_FAILED;

    return AcquireFrameAndCopy(state, outBuffer, bufferSize,
        outWidth, outHeight, timeoutMs);
}

// ================================================================
//  内部: BGRA 缓冲区编码为 PNG
// ================================================================

static int EncodeBGRAToPNG(
    const uint8_t* bgraData,
    int width, int height,
    uint8_t* outPngBuffer,
    int* inoutPngSize
) {
    if (!bgraData || !outPngBuffer || !inoutPngSize) return -1;

    try {
        cv::Mat img(height, width, CV_8UC4,
            const_cast<uint8_t*>(bgraData),
            (size_t)width * 4);

        std::vector<uchar> pngBuf;
        if (!cv::imencode(".png", img, pngBuf)) {
            SetWgcError("PNG encoding failed");
            return -2;
        }

        int pngSize = (int)pngBuf.size();
        if (pngSize > *inoutPngSize) {
            *inoutPngSize = pngSize;
            return WGC_ERR_BUFFER_TOO_SMALL;
        }

        memcpy(outPngBuffer, pngBuf.data(), pngSize);
        *inoutPngSize = pngSize;
        return WGC_OK;

    } catch (...) {
        SetWgcError("PNG encoding exception");
        return -2;
    }
}

// ================================================================
//  ④ PNG 快捷函数
// ================================================================

int WgcCaptureWindowToPNG(
    void* hwnd,
    uint8_t* outPngBuffer,
    int* inoutPngSize,
    int timeoutMs
) {
    if (!hwnd || !outPngBuffer || !inoutPngSize) {
        return WgcError(WGC_ERR_NO_WINDOW, "Invalid parameters");
    }

    int width = 0, height = 0;
    int ret = WgcGetWindowSize(hwnd, &width, &height);
    if (ret != WGC_OK) return ret;

    int rawSize = width * height * 4;
    std::vector<uint8_t> rawBuf(rawSize);

    int w = 0, h = 0;
    ret = WgcCaptureWindow(hwnd, rawBuf.data(), rawSize, &w, &h, timeoutMs);
    if (ret != WGC_OK) return ret;

    return EncodeBGRAToPNG(rawBuf.data(), w, h, outPngBuffer, inoutPngSize);
}

int WgcCaptureMonitorToPNG(
    void* hMonitor,
    uint8_t* outPngBuffer,
    int* inoutPngSize,
    int timeoutMs
) {
    if (!outPngBuffer || !inoutPngSize) {
        return WgcError(WGC_ERR_NO_MONITOR, "Invalid parameters");
    }

    HMONITOR mon = (HMONITOR)hMonitor;
    if (!mon) {
        POINT pt = { 0, 0 };
        mon = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
    }

    auto state = GetOrCreateMonitorSession(mon);
    if (!state) return WGC_ERR_CAPTURE_FAILED;

    // v2.0.0: lastWidth/lastHeight 的读持 frameMu — 与截图线程的写互斥
    int rawSize = 0;
    {
        std::lock_guard<std::mutex> l(state->frameMu);
        rawSize = state->lastWidth * state->lastHeight * 4;
    }
    if (rawSize <= 0) {
        return WgcError(WGC_ERR_CAPTURE_FAILED, "Invalid capture size");
    }
    std::vector<uint8_t> rawBuf(rawSize);

    int w = 0, h = 0;
    int ret = WgcCaptureMonitor(hMonitor, rawBuf.data(), rawSize, &w, &h, timeoutMs);
    if (ret != WGC_OK) return ret;

    return EncodeBGRAToPNG(rawBuf.data(), w, h, outPngBuffer, inoutPngSize);
}

// ================================================================
//  ⑤ 信息查询
// ================================================================

int WgcGetWindowSize(void* hwnd, int* outWidth, int* outHeight) {
    if (!hwnd || !outWidth || !outHeight) {
        return WgcError(WGC_ERR_NO_WINDOW, "Invalid parameters");
    }

    HWND h = (HWND)hwnd;
    if (!IsWindow(h)) {
        return WgcError(WGC_ERR_NO_WINDOW, "Invalid window handle");
    }

    if (!IsWindowVisible(h) || IsIconic(h)) {
        return WgcError(WGC_ERR_NO_WINDOW, "Window is not visible or minimized");
    }

    if (g_wgcInitialized.load(std::memory_order_acquire)) {
        try {
            auto item = CreateCaptureItemForWindow(h);
            if (item) {
                auto size = item.Size();
                *outWidth = size.Width;
                *outHeight = size.Height;
                return WGC_OK;
            }
        } catch (...) {}
    }

    RECT rect;
    if (GetClientRect(h, &rect)) {
        *outWidth = rect.right - rect.left;
        *outHeight = rect.bottom - rect.top;
        return WGC_OK;
    }

    return WgcError(WGC_ERR_NO_WINDOW, "Failed to get window size");
}

int WgcIsSupported(void) {
    try {
        auto factory = winrt::get_activation_factory<
            wgc::GraphicsCaptureItem>();
        return (factory != nullptr) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

// ================================================================
//  错误信息查询
// ================================================================

extern "C" WGC_API const char* WgcGetLastError(void) {
    return g_wgcLastError.c_str();
}
